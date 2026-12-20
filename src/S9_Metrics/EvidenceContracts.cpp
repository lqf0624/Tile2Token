#include "S9_Metrics/EvidenceContracts.h"

#include "Core/TextSupport.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <sstream>

namespace TileSim {
namespace S9 {

namespace {

std::string quote(const std::string &value) {
    return "\"" + Core::escape_json_string(value) + "\"";
}

void append_issue(Core::TailCauseChainReport &report, const std::string &issue) {
    report.attribution_audit_issues.push_back(issue);
}

bool starts_with(const std::string &value, const std::string &prefix) {
    return value.compare(0, prefix.size(), prefix) == 0;
}

bool is_modeled_causal_subsystem(Core::SubsystemId subsystem) {
    switch (subsystem) {
        case Core::SubsystemId::S0:
        case Core::SubsystemId::S1:
        case Core::SubsystemId::S2:
        case Core::SubsystemId::S3:
        case Core::SubsystemId::S4:
        case Core::SubsystemId::S5:
        case Core::SubsystemId::S6:
            return true;
        case Core::SubsystemId::S7:
        case Core::SubsystemId::S8:
        case Core::SubsystemId::S9:
            return false;
    }
    return false;
}

bool evidence_link_resolves(const Core::TailCauseChainReport &report,
                            const std::string &evidence_link) {
    const auto resolves_in = [&evidence_link](const std::vector<std::string> &links) {
        return std::any_of(links.begin(), links.end(), [&evidence_link](const std::string &link) {
            return link == evidence_link || starts_with(link, evidence_link + ":");
        });
    };
    return resolves_in(report.validation_links) || resolves_in(report.metric_evidence_links) ||
           resolves_in(report.resource_evidence_links);
}

bool has_propagation_node(const Core::TailCauseChainReport &report,
                          const Core::TailAttributionRankRecord &record) {
    const bool has_cause = std::any_of(report.cause_chain.begin(), report.cause_chain.end(),
                                       [&record](const Core::TailCauseChainLink &link) {
                                           return link.subsystem == record.subsystem &&
                                                  link.cause_code == record.component_code;
                                       });
    const bool has_factor =
        std::any_of(report.contributing_factors.begin(), report.contributing_factors.end(),
                    [&record](const Core::TailContributingFactor &factor) {
                        return factor.subsystem == record.subsystem &&
                               factor.factor_code == record.component_code;
                    });
    return has_cause || has_factor;
}

bool propagation_nodes_are_valid(const Core::TailCauseChainReport &report) {
    if (report.observation_end_time_ps <= report.observation_start_time_ps ||
        report.cause_chain.empty() || report.contributing_factors.empty()) {
        return false;
    }
    const bool causes_valid =
        std::all_of(report.cause_chain.begin(), report.cause_chain.end(),
                    [&report](const Core::TailCauseChainLink &link) {
                        return !link.cause_code.empty() && !link.title.empty() &&
                               !link.evidence.empty() && link.end_time_ps >= link.start_time_ps &&
                               link.start_time_ps >= report.observation_start_time_ps &&
                               link.end_time_ps <= report.observation_end_time_ps;
                    });
    const bool causes_ordered = std::is_sorted(
        report.cause_chain.begin(), report.cause_chain.end(),
        [](const Core::TailCauseChainLink &lhs, const Core::TailCauseChainLink &rhs) {
            return lhs.start_time_ps < rhs.start_time_ps ||
                   (lhs.start_time_ps == rhs.start_time_ps && lhs.end_time_ps < rhs.end_time_ps);
        });
    const bool factors_valid =
        std::all_of(report.contributing_factors.begin(), report.contributing_factors.end(),
                    [](const Core::TailContributingFactor &factor) {
                        return !factor.factor_code.empty() && !factor.detail.empty() &&
                               std::isfinite(factor.score) && factor.score > 0.0;
                    });
    return causes_valid && causes_ordered && factors_valid;
}

} // namespace

const std::vector<ReportFieldEvidenceRule> &report_field_evidence_rules() {
    static const std::vector<ReportFieldEvidenceRule> rules = {
        {"validation_report", "validation_lane", "TraceProvenance",
         "Resolve source_mode and calibration_level into one validation lane.",
         "source_and_calibration_compatibility",
         "Only the resolved lane's registered evidence scope."},
        {"validation_report", "evidence_tier", "ValidationCheck[]",
         "Downgrade the tier when a required validation gate is absent or fails.",
         "validation_gate_completeness", "No stronger than the weakest required gate."},
        {"validation_report", "error_budget", "HeldOutBaseline + ExecutionEnvelope",
         "Compare each registered metric with its purpose-isolated held-out baseline.",
         "held_out_error_budget", "The registered operating region and held-out population only."},
        {"metrics_report", "summary.throughput_requests_per_second",
         "RequestMetricsRecord[] + observation_window",
         "Divide completed requests by the nonzero observation duration.",
         "request_conservation_and_window", "The report's bounded execution range only."},
        {"metrics_report", "tail_latency_summary.ttft_ps", "RequestMetricsRecord[]",
         "Compute deterministic order-statistic P50/P95/P99 from completed request TTFT.",
         "request_metric_identity", "Only requests represented in the metric sample."},
        {"metrics_report", "tail_latency_summary.tpot_ps", "RequestMetricsRecord[]",
         "Compute deterministic order-statistic P50/P95/P99 from valid decode TPOT samples.",
         "decode_sample_availability", "Only requests with modeled decode-step evidence."},
        {"metrics_report", "tail_latency_summary.end_to_end_latency_ps", "RequestMetricsRecord[]",
         "Compute completion minus arrival and deterministic order statistics.",
         "request_lifecycle_conservation", "Only completed requests in the observation window."},
        {"metrics_report", "system_summary.fabric_utilization_ratio", "S6 Fabric ExecutionRecord[]",
         "Divide capacity-normalized Fabric busy time by active-domain observation time.",
         "fabric_timeline_availability", "Only the executed S6 domains and time window."},
        {"tail_cause_chain_report", "cause_chain", "S1 runtime + S3/S4/S6 evidence links",
         "Join events by request, batch, phase, and resource identities.",
         "propagation_node_completeness", "Bounded explanation; missing nodes force downgrade."},
        {"tail_cause_chain_report", "cause_chain[].network_intervals",
         "Committed network-ready/completion causes and Flow DES per-hop events",
         "Partition each parent network wait along its committed critical branch; do not add "
         "parallel transfers or child durations to parent ranking totals.",
         "network_interval_partition_conservation",
         "Modeled queue, serialization, propagation and retry timing; unsupported detail is "
         "explicitly unresolved, not a hardware calibration claim."},
        {"tail_cause_chain_report", "attribution_ranking.score_ps",
         "Matched runtime, memory, device, and Fabric delay evidence",
         "Convert latency contributions to picoseconds without synthetic residual filling.",
         "finite_nonnegative_score", "Observed contributing components only."},
        {"tail_cause_chain_report", "attribution_ranking.share",
         "TailAttributionRankRecord[].score_ps",
         "Normalize every positive score by the same total score.",
         "attribution_share_conservation", "A relative ranking, not unexplained wall time."},
        {"design_space_report", "ranking", "CandidateRun instances",
         "Rank candidate-owned Analytical and optional DES metrics with deterministic ties.",
         "candidate_run_identity", "The candidate execution scope and evidence tier only."},
        {"design_space_report", "analytical_vs_des_disagreements",
         "Paired candidate Analytical and DES run instances",
         "Compare only digest-bound runs for the same executable candidate.", "paired_run_digest",
         "The paired candidate and resolved fidelity only."},
        {"calibration_workflow_report", "scopes.selected_model",
         "Purpose=calibration CalibrationObservation[]",
         "Use deterministic leave-one-out model selection and refit on calibration samples.",
         "asset_hash_unit_region_and_purpose", "The registered operating region only."},
        {"calibration_workflow_report", "scopes.held_out_p95_relative_error",
         "Purpose=held_out_validation CalibrationObservation[]",
         "Evaluate the selected model without refitting on held-out observations.",
         "held_out_purpose_isolation",
         "Workflow consistency for fixtures; real claims require real assets."},
        {"agent_orchestration_report", "tool_calls", "StructuredAgentIntent",
         "Record the fixed parse, validate, freeze, execute, and query sequence.",
         "frozen_configuration_digest", "The immutable run instance and emitted artifacts only."}};
    return rules;
}

Core::ContractResult
validate_report_field_evidence_rules(const std::vector<ReportFieldEvidenceRule> &rules) {
    if (rules.empty()) {
        return Core::contract_fail_closed(
            Core::ErrorCategory::ContractViolation, "S9_EVIDENCE_MAP_EMPTY",
            "the report-field evidence map cannot be empty", "report_field_evidence_map");
    }
    std::set<std::string> identities;
    for (const auto &rule : rules) {
        if (rule.report_kind.empty() || rule.field_path.empty() || rule.source_object.empty() ||
            rule.computation_rule.empty() || rule.validation_check.empty() ||
            rule.allowed_claim.empty()) {
            return Core::contract_fail_closed(
                Core::ErrorCategory::ContractViolation, "S9_EVIDENCE_RULE_INCOMPLETE",
                "every evidence rule field is required", rule.report_kind + ":" + rule.field_path);
        }
        if (!identities.insert(rule.report_kind + ":" + rule.field_path).second) {
            return Core::contract_fail_closed(Core::ErrorCategory::ContractViolation,
                                              "S9_EVIDENCE_RULE_DUPLICATE",
                                              "report kind and field path must be unique",
                                              rule.report_kind + ":" + rule.field_path);
        }
    }
    return Core::contract_success();
}

std::string report_field_evidence_map_json() {
    const auto &rules = report_field_evidence_rules();
    const Core::ContractResult validation = validate_report_field_evidence_rules(rules);
    std::ostringstream out;
    out << "{" << "\"schema_version\":" << quote(kReportFieldEvidenceMapSchemaVersion) << ","
        << "\"status\":" << quote(validation.succeeded() ? "pass" : "fail") << "," << "\"rules\":[";
    for (std::size_t index = 0; index < rules.size(); ++index) {
        if (index > 0) {
            out << ",";
        }
        const auto &rule = rules[index];
        out << "{" << "\"report_kind\":" << quote(rule.report_kind) << ","
            << "\"field_path\":" << quote(rule.field_path) << ","
            << "\"source_object\":" << quote(rule.source_object) << ","
            << "\"computation_rule\":" << quote(rule.computation_rule) << ","
            << "\"validation_check\":" << quote(rule.validation_check) << ","
            << "\"allowed_claim\":" << quote(rule.allowed_claim) << "}";
    }
    out << "]}";
    return out.str();
}

void apply_tail_attribution_audit(Core::TailCauseChainReport &report) {
    report.attribution_audit_status = "failed";
    report.attribution_evidence_tier = "unavailable";
    report.attribution_score_total_ps = 0.0;
    report.attribution_share_sum = 0.0;
    report.attribution_conserved = false;
    report.attribution_propagation_complete = false;
    report.attribution_audit_issues.clear();

    bool ranking_valid = !report.attribution_ranking.empty();
    if (report.attribution_ranking.empty()) {
        append_issue(report, "attribution_ranking_empty");
    }
    double previous_score = std::numeric_limits<double>::infinity();
    std::set<std::string> component_codes;
    bool ranking_nodes_resolve = true;
    for (std::size_t index = 0; index < report.attribution_ranking.size(); ++index) {
        const auto &record = report.attribution_ranking[index];
        if (starts_with(record.component_code, "fidelity_scope_")) {
            ranking_valid = false;
            ranking_nodes_resolve = false;
            append_issue(report,
                         "claim_scope_sentinel_in_latency_ranking:" + record.component_code);
            continue;
        }
        if (!is_modeled_causal_subsystem(record.subsystem)) {
            ranking_valid = false;
            ranking_nodes_resolve = false;
            append_issue(report, "noncausal_subsystem_in_latency_ranking:" +
                                     Core::to_string(record.subsystem));
        }
        if (!std::isfinite(record.score_ps) || record.score_ps <= 0.0 ||
            !std::isfinite(record.share) || record.share < 0.0 || record.share > 1.0 ||
            record.rank != index + 1U || record.score_ps > previous_score ||
            record.component_code.empty() || record.evidence_link.empty() ||
            !component_codes.insert(record.component_code).second) {
            ranking_valid = false;
            append_issue(report, "invalid_attribution_record:" + record.component_code);
        }
        if (!has_propagation_node(report, record)) {
            ranking_nodes_resolve = false;
            append_issue(report, "attribution_propagation_node_missing:" + record.component_code);
        }
        if (!evidence_link_resolves(report, record.evidence_link)) {
            ranking_nodes_resolve = false;
            append_issue(report, "attribution_evidence_link_unresolved:" + record.component_code);
        }
        previous_score = record.score_ps;
        if (std::isfinite(record.score_ps) && record.score_ps > 0.0) {
            const double score_total = report.attribution_score_total_ps + record.score_ps;
            if (std::isfinite(score_total)) {
                report.attribution_score_total_ps = score_total;
            } else {
                ranking_valid = false;
                append_issue(report, "attribution_score_total_not_finite");
            }
        }
        if (std::isfinite(record.share) && record.share >= 0.0 && record.share <= 1.0) {
            const double share_sum = report.attribution_share_sum + record.share;
            if (std::isfinite(share_sum)) {
                report.attribution_share_sum = share_sum;
            } else {
                ranking_valid = false;
                append_issue(report, "attribution_share_sum_not_finite");
            }
        }
    }
    if (ranking_valid && report.attribution_score_total_ps > 0.0) {
        for (const auto &record : report.attribution_ranking) {
            const double expected = record.score_ps / report.attribution_score_total_ps;
            if (std::abs(record.share - expected) > 1e-9) {
                ranking_valid = false;
                append_issue(report, "attribution_share_mismatch:" + record.component_code);
            }
        }
        if (std::abs(report.attribution_share_sum - 1.0) > 1e-9) {
            ranking_valid = false;
            append_issue(report, "attribution_share_sum_not_conserved");
        }
    }
    // Child intervals refine a parent duration; never add them to the ranking total.
    const std::set<std::string> network_codes = {
        "network_queue_wait", "network_shared_service", "network_serialization", "network_service", "network_propagation", "network_completion",
        "network_retry_queue_wait", "network_retry_serialization", "network_retry_service", "network_retry_propagation",
        "network_release_wait", "network_proxy_credit_wait", "network_proxy_post_wait",
        "network_proxy_completion_wait", "network_unresolved"};
    for (const auto &parent : report.cause_chain) {
        if (parent.network_intervals.empty())
            continue;
        bool valid = parent.cause_code == "collective_network_wait" ||
                     parent.cause_code == "kv_handoff_network_wait" ||
                     parent.cause_code == "kv_swap_network_wait";
        uint64_t cursor = parent.start_time_ps;
        for (const auto &part : parent.network_intervals) {
            const bool unresolved = part.component_code == "network_unresolved";
            const bool endpoint_wait = part.component_code == "network_release_wait" ||
                                       part.component_code == "network_proxy_credit_wait" ||
                                       part.component_code == "network_proxy_post_wait" ||
                                       part.component_code == "network_proxy_completion_wait";
            valid = valid && network_codes.count(part.component_code) &&
                    part.start_time_ps == cursor && part.end_time_ps > cursor &&
                    part.end_time_ps <= parent.end_time_ps && !part.demand_id.empty() &&
                    !part.evidence.empty() && evidence_link_resolves(report, part.evidence) &&
                    (unresolved == !part.unresolved_reason.empty()) &&
                    ((unresolved || endpoint_wait) || !part.link_id.empty());
            cursor = part.end_time_ps;
        }
        if (!valid || cursor != parent.end_time_ps) {
            ranking_valid = false;
            append_issue(report, "network_interval_partition_invalid:" + parent.cause_id);
        }
    }
    report.attribution_conserved = ranking_valid;
    const bool propagation_nodes_valid = propagation_nodes_are_valid(report);
    if (!propagation_nodes_valid) {
        append_issue(report, "required_propagation_node_missing_or_invalid");
    }
    report.attribution_propagation_complete =
        !report.validation_links.empty() && !report.metric_evidence_links.empty() &&
        !report.resource_evidence_links.empty() && propagation_nodes_valid &&
        ranking_nodes_resolve && report.unresolved_gaps.empty();
    if (ranking_valid && !report.attribution_propagation_complete) {
        append_issue(report, "required_propagation_node_missing_or_unresolved");
    }

    if (!ranking_valid) {
        report.attribution_audit_status = "failed";
        report.attribution_evidence_tier = "invalid_attribution";
    } else if (!report.attribution_propagation_complete) {
        report.attribution_audit_status = "degraded";
        report.attribution_evidence_tier = "partial_attribution";
    } else {
        report.attribution_audit_status = "passed";
        report.attribution_evidence_tier = "conserved_attribution";
    }
}

} // namespace S9
} // namespace TileSim
