#include "Core/SimulationTypes.h"
#include "Core/ResourceConvergence.h"
#include "Core/ResourceSemanticTypes.h"
#include "Core/TextSupport.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <iomanip>
#include <set>
#include <optional>
#include <sstream>
#include <stdexcept>

namespace TileSim {
namespace Core {

namespace {

const S1RuntimeRequestSummary* select_tail_request(
    const std::map<std::string, S1RuntimeRequestSummary>& request_summaries) {
    const S1RuntimeRequestSummary* selected = nullptr;
    for (const auto& [_, summary] : request_summaries) {
        if (!summary.completed && !summary.rejected) {
            continue;
        }
        if (selected == nullptr) {
            selected = &summary;
            continue;
        }

        const uint64_t selected_time = selected->completed ? selected->completion_time_ps : selected->arrival_time_ps;
        const uint64_t current_time = summary.completed ? summary.completion_time_ps : summary.arrival_time_ps;
        if (current_time > selected_time) {
            selected = &summary;
        }
    }
    return selected;
}

bool is_held_out_metric_lane(const TraceProvenance& provenance) {
    return provenance.source_mode == TraceSourceMode::RealTrace &&
           (provenance.calibration_level == CalibrationLevel::HeldOutValidated ||
            provenance.allowed_claim_scope == AllowedClaimScope::HeldOutValidation);
}

std::string resolve_metric_lane(const TraceProvenance& provenance) {
    if (is_held_out_metric_lane(provenance)) {
        return "held_out_real_trace";
    }
    switch (provenance.source_mode) {
        case TraceSourceMode::RealTrace:
            return "real_trace_calibration";
        case TraceSourceMode::SyntheticTrace:
            return "synthetic_consistency";
        case TraceSourceMode::CompatibilityHarnessTrace:
            return "compatibility_cross_check";
        case TraceSourceMode::Unknown:
            break;
    }
    return "unknown";
}

std::string resolve_metric_evidence_tier(const TraceProvenance& provenance,
                                         bool has_fabric_timeline,
                                         const ResourceConvergenceReport* resource_convergence_report) {
    const bool has_complete_resource_convergence =
        resource_convergence_report != nullptr && resource_convergence_report->complete();
    if (is_held_out_metric_lane(provenance)) {
        return has_fabric_timeline && has_complete_resource_convergence
            ? "held_out_metric_with_resource_convergence"
            : "held_out_metric_runtime_only";
    }
    switch (provenance.source_mode) {
        case TraceSourceMode::RealTrace:
            return "real_trace_metric_calibration";
        case TraceSourceMode::SyntheticTrace:
            return has_complete_resource_convergence
                ? "synthetic_consistency_with_resource_convergence"
                : "synthetic_consistency";
        case TraceSourceMode::CompatibilityHarnessTrace:
            return "compatibility_metric_cross_check";
        case TraceSourceMode::Unknown:
            break;
    }
    return "unknown";
}

std::string format_ratio(double value) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(2) << value;
    return out.str();
}

std::string format_ratio_or_null(double value) {
    return std::isfinite(value) ? format_ratio(value) : "null";
}

std::string format_auditable_number(double value) {
    if (!std::isfinite(value)) {
        return "null";
    }
    std::ostringstream out;
    out << std::setprecision(17) << value;
    return out.str();
}

std::string detail_field_value(const std::string& detail,
                               const std::string& field_name) {
    const std::string prefix = field_name + "=";
    const size_t start = detail.find(prefix);
    if (start == std::string::npos) {
        return "";
    }
    const size_t value_start = start + prefix.size();
    const size_t value_end = detail.find(':', value_start);
    if (value_end == std::string::npos) {
        return detail.substr(value_start);
    }
    return detail.substr(value_start, value_end - value_start);
}

uint64_t detail_uint64_field_value(const std::string& detail,
                                   const std::string& field_name) {
    const std::string value = detail_field_value(detail, field_name);
    if (value.empty()) {
        return 0;
    }
    try {
        return static_cast<uint64_t>(std::stoull(value));
    } catch (const std::exception&) {
        return 0;
    }
}

uint64_t nearest_rank_percentile(const std::vector<uint64_t>& sorted_values, const uint64_t percentile) {
    if (sorted_values.empty()) {
        return 0;
    }
    const uint64_t rank =
        std::max<uint64_t>(1, (percentile * static_cast<uint64_t>(sorted_values.size()) + 99) / 100);
    const size_t index = static_cast<size_t>(std::min<uint64_t>(
        static_cast<uint64_t>(sorted_values.size() - 1),
        rank - 1));
    return sorted_values[index];
}

MetricDistributionSummary summarize_distribution(std::vector<uint64_t> values) {
    MetricDistributionSummary summary;
    if (values.empty()) {
        return summary;
    }
    std::sort(values.begin(), values.end());
    summary.sample_count = static_cast<uint64_t>(values.size());
    summary.p50_ps = nearest_rank_percentile(values, 50);
    summary.p95_ps = nearest_rank_percentile(values, 95);
    summary.p99_ps = nearest_rank_percentile(values, 99);
    summary.max_ps = values.back();
    return summary;
}

std::string metric_distribution_to_json(const MetricDistributionSummary& summary) {
    std::ostringstream out;
    out << "{"
        << "\"sample_count\":" << summary.sample_count << ","
        << "\"p50_ps\":" << summary.p50_ps << ","
        << "\"p95_ps\":" << summary.p95_ps << ","
        << "\"p99_ps\":" << summary.p99_ps << ","
        << "\"max_ps\":" << summary.max_ps
        << "}";
    return out.str();
}

std::string subject_refs_to_json(const std::vector<StructuredSubjectRef>& refs) {
    std::ostringstream out;
    out << "[";
    for (size_t index = 0; index < refs.size(); ++index) {
        if (index > 0) {
            out << ",";
        }
        out << TileSim::Core::to_json(refs[index]);
    }
    out << "]";
    return out.str();
}

std::string evidence_refs_to_json(const std::vector<StructuredEvidenceRef>& refs) {
    std::ostringstream out;
    out << "[";
    for (size_t index = 0; index < refs.size(); ++index) {
        if (index > 0) {
            out << ",";
        }
        out << TileSim::Core::to_json(refs[index]);
    }
    out << "]";
    return out.str();
}

std::string attribution_rank_to_json(const TailAttributionRankRecord& record) {
    std::ostringstream out;
    out << "{"
        << "\"attribution_id\":\"" << escape_json_string(record.attribution_id) << "\","
        << "\"rank\":" << record.rank << ","
        << "\"subsystem\":\"" << escape_json_string(to_string(record.subsystem)) << "\","
        << "\"component_code\":\"" << escape_json_string(record.component_code) << "\","
        << "\"detail\":\"" << escape_json_string(record.detail) << "\","
        << "\"score_ps\":" << format_auditable_number(record.score_ps) << ","
        << "\"share\":" << format_auditable_number(record.share) << ","
        << "\"evidence_link\":\"" << escape_json_string(record.evidence_link) << "\","
        << "\"subject_refs\":" << subject_refs_to_json(record.subject_refs) << ","
        << "\"evidence_refs\":" << evidence_refs_to_json(record.evidence_refs)
        << "}";
    return out.str();
}

std::string fabric_domain_utilization_to_json(const FabricDomainUtilizationRecord& record) {
    std::ostringstream out;
    out << "{"
        << "\"domain_id\":\"" << escape_json_string(record.domain_id) << "\","
        << "\"record_count\":" << record.record_count << ","
        << "\"busy_time_ps\":" << record.busy_time_ps << ","
        << "\"observation_window_ps\":" << record.observation_window_ps << ","
        << "\"utilization_ratio\":" << format_ratio(record.utilization_ratio) << ","
        << "\"queue_delay_us\":" << format_ratio(record.queue_delay_us) << ","
        << "\"congestion_delay_us\":" << format_ratio(record.congestion_delay_us) << ","
        << "\"runtime_us\":" << format_ratio(record.runtime_us) << ","
        << "\"queue_delay_ratio\":" << format_ratio(record.queue_delay_ratio) << ","
        << "\"congestion_delay_ratio\":" << format_ratio(record.congestion_delay_ratio) << ","
        << "\"subject_refs\":" << subject_refs_to_json(record.subject_refs);
    if (!record.topology_domain_ref.artifact_id.empty()) {
        out << ",\"topology_domain_ref\":" << TileSim::Core::to_json(record.topology_domain_ref);
    }
    out << "}";
    return out.str();
}

std::string fabric_request_contribution_to_json(const FabricRequestContributionRecord& record) {
    std::ostringstream out;
    out << "{"
        << "\"request_id\":\"" << escape_json_string(record.request_id) << "\","
        << "\"record_count\":" << record.record_count << ","
        << "\"busy_time_ps\":" << record.busy_time_ps << ","
        << "\"queue_delay_us\":" << format_ratio(record.queue_delay_us) << ","
        << "\"congestion_delay_us\":" << format_ratio(record.congestion_delay_us) << ","
        << "\"runtime_us\":" << format_ratio(record.runtime_us) << ","
        << "\"queue_delay_ratio\":" << format_ratio(record.queue_delay_ratio) << ","
        << "\"congestion_delay_ratio\":" << format_ratio(record.congestion_delay_ratio) << ","
        << "\"dominant_domain_id\":\"" << escape_json_string(record.dominant_domain_id) << "\","
        << "\"dominant_phase_id\":\"" << escape_json_string(record.dominant_phase_id) << "\","
        << "\"dominant_collective_id\":\"" << escape_json_string(record.dominant_collective_id) << "\","
        << "\"dominant_delay_kind\":\"" << escape_json_string(record.dominant_delay_kind) << "\","
        << "\"network_profile\":\"" << escape_json_string(record.network_profile) << "\","
        << "\"network_profile_selection\":\""
        << escape_json_string(record.network_profile_selection) << "\","
        << "\"network_profile_asset_id\":\""
        << escape_json_string(record.network_profile_asset_id) << "\","
        << "\"network_profile_claim_scope\":\""
        << escape_json_string(record.network_profile_claim_scope) << "\""
        << "}";
    return out.str();
}

std::string fabric_phase_contribution_to_json(const FabricPhaseContributionRecord& record) {
    std::ostringstream out;
    out << "{"
        << "\"request_id\":\"" << escape_json_string(record.request_id) << "\","
        << "\"collective_id\":\"" << escape_json_string(record.collective_id) << "\","
        << "\"phase_id\":\"" << escape_json_string(record.phase_id) << "\","
        << "\"domain_id\":\"" << escape_json_string(record.domain_id) << "\","
        << "\"record_count\":" << record.record_count << ","
        << "\"busy_time_ps\":" << record.busy_time_ps << ","
        << "\"queue_delay_us\":" << format_ratio(record.queue_delay_us) << ","
        << "\"congestion_delay_us\":" << format_ratio(record.congestion_delay_us) << ","
        << "\"runtime_us\":" << format_ratio(record.runtime_us) << ","
        << "\"queue_delay_ratio\":" << format_ratio(record.queue_delay_ratio) << ","
        << "\"congestion_delay_ratio\":" << format_ratio(record.congestion_delay_ratio) << ","
        << "\"dominant_delay_kind\":\"" << escape_json_string(record.dominant_delay_kind) << "\","
        << "\"memory_event_id\":\"" << escape_json_string(record.memory_event_id) << "\","
        << "\"memory_operation\":\"" << escape_json_string(record.memory_operation) << "\","
        << "\"memory_match_status\":\"" << escape_json_string(record.memory_match_status) << "\","
        << "\"memory_latency_us\":" << format_ratio(record.memory_latency_us) << ","
        << "\"device_task_id\":\"" << escape_json_string(record.device_task_id) << "\","
        << "\"device_profile\":\"" << escape_json_string(record.device_profile) << "\","
        << "\"device_profile_selection\":\""
        << escape_json_string(record.device_profile_selection) << "\","
        << "\"device_profile_asset_id\":\""
        << escape_json_string(record.device_profile_asset_id) << "\","
        << "\"device_profile_claim_scope\":\""
        << escape_json_string(record.device_profile_claim_scope) << "\","
        << "\"device_stream_id\":\"" << escape_json_string(record.device_stream_id) << "\","
        << "\"device_match_status\":\"" << escape_json_string(record.device_match_status) << "\","
        << "\"network_profile\":\"" << escape_json_string(record.network_profile) << "\","
        << "\"network_profile_selection\":\""
        << escape_json_string(record.network_profile_selection) << "\","
        << "\"network_profile_asset_id\":\""
        << escape_json_string(record.network_profile_asset_id) << "\","
        << "\"network_profile_claim_scope\":\""
        << escape_json_string(record.network_profile_claim_scope) << "\","
        << "\"device_latency_us\":" << format_ratio(record.device_latency_us) << ","
        << "\"device_occupancy_ratio\":" << format_ratio(record.device_occupancy_ratio) << ","
        << "\"device_contention_delay_us\":" << format_ratio(record.device_contention_delay_us) << ","
        << "\"resource_convergence_status\":\"" << escape_json_string(record.resource_convergence_status) << "\","
        << "\"transfer_kind\":\"" << escape_json_string(record.transfer_kind) << "\","
        << "\"not_s5_collective\":" << (record.not_s5_collective ? "true" : "false") << ","
        << "\"pd_handoff_id\":\"" << escape_json_string(record.pd_handoff_id) << "\","
        << "\"pd_disaggregation_group_id\":\"" << escape_json_string(record.pd_disaggregation_group_id) << "\","
        << "\"pd_source_placement_group_id\":\"" << escape_json_string(record.pd_source_placement_group_id) << "\","
        << "\"pd_destination_placement_group_id\":\"" << escape_json_string(record.pd_destination_placement_group_id) << "\""
        << "}";
    return out.str();
}

bool is_pd_handoff_phase(const FabricPhaseContributionRecord& record) {
    return record.transfer_kind == "pd_kv_handoff" || record.memory_operation == "kv_handoff";
}

PDDisaggregationMetricsSummary summarize_pd_disaggregation(
    const std::vector<FabricPhaseContributionRecord>& records) {
    PDDisaggregationMetricsSummary summary;
    const FabricPhaseContributionRecord* dominant = nullptr;
    double dominant_score = 0.0;
    for (const auto& record : records) {
        if (!is_pd_handoff_phase(record)) {
            continue;
        }
        summary.has_handoff_evidence = true;
        summary.handoff_record_count += record.record_count;
        summary.handoff_busy_time_ps += record.busy_time_ps;
        summary.handoff_latency_us += record.memory_latency_us;
        summary.handoff_queue_delay_us += record.queue_delay_us;
        summary.handoff_congestion_delay_us += record.congestion_delay_us;
        summary.handoff_runtime_us += record.runtime_us;
        const double score = record.memory_latency_us + record.queue_delay_us + record.congestion_delay_us;
        if (dominant == nullptr || score > dominant_score ||
            (score == dominant_score && record.busy_time_ps > dominant->busy_time_ps)) {
            dominant = &record;
            dominant_score = score;
        }
    }
    if (dominant != nullptr) {
        summary.dominant_handoff_request_id = dominant->request_id;
        summary.dominant_handoff_phase_id = dominant->phase_id;
        summary.dominant_handoff_domain_id = dominant->domain_id;
        summary.dominant_handoff_id = dominant->pd_handoff_id.empty() ? dominant->collective_id : dominant->pd_handoff_id;
        summary.dominant_source_placement_group_id = dominant->pd_source_placement_group_id;
        summary.dominant_destination_placement_group_id = dominant->pd_destination_placement_group_id;
    }
    return summary;
}

void attach_runtime_pd_disaggregation_metrics(
    PDDisaggregationMetricsSummary& summary,
    const std::map<std::string, S1RuntimeRequestSummary>& request_summaries) {
    for (const auto& [_, request] : request_summaries) {
        if (request.kv_handoff_ready_time_ps == 0) {
            continue;
        }
        summary.has_handoff_evidence = true;
        summary.handoff_ready_event_count += 1;
        const uint64_t wait_for_handoff = request.kv_handoff_ready_time_ps >= request.arrival_time_ps
            ? request.kv_handoff_ready_time_ps - request.arrival_time_ps
            : 0;
        const uint64_t wait_after_handoff = request.admitted && request.admit_time_ps >= request.kv_handoff_ready_time_ps
            ? request.admit_time_ps - request.kv_handoff_ready_time_ps
            : 0;
        summary.decode_wait_for_handoff_ps += wait_for_handoff;
        summary.decode_wait_after_handoff_ps += wait_after_handoff;
        if (wait_for_handoff > summary.max_decode_wait_for_handoff_ps ||
            wait_after_handoff > summary.max_decode_wait_after_handoff_ps ||
            summary.dominant_runtime_handoff_request_id.empty()) {
            summary.max_decode_wait_for_handoff_ps = wait_for_handoff;
            summary.max_decode_wait_after_handoff_ps = wait_after_handoff;
            summary.dominant_runtime_handoff_request_id = request.request_id;
            summary.dominant_runtime_handoff_id = request.kv_handoff_id;
        }
    }
}

void refresh_pd_disaggregation_metrics(SystemMetricsInput& input) {
    input.pd_disaggregation = summarize_pd_disaggregation(input.phase_fabric_contributions);
}

std::string pd_disaggregation_summary_to_json(const PDDisaggregationMetricsSummary& summary) {
    std::ostringstream out;
    out << "{"
        << "\"has_handoff_evidence\":" << (summary.has_handoff_evidence ? "true" : "false") << ","
        << "\"handoff_record_count\":" << summary.handoff_record_count << ","
        << "\"handoff_busy_time_ps\":" << summary.handoff_busy_time_ps << ","
        << "\"handoff_latency_us\":" << format_ratio(summary.handoff_latency_us) << ","
        << "\"handoff_queue_delay_us\":" << format_ratio(summary.handoff_queue_delay_us) << ","
        << "\"handoff_congestion_delay_us\":" << format_ratio(summary.handoff_congestion_delay_us) << ","
        << "\"handoff_runtime_us\":" << format_ratio(summary.handoff_runtime_us) << ","
        << "\"handoff_ready_event_count\":" << summary.handoff_ready_event_count << ","
        << "\"decode_wait_for_handoff_ps\":" << summary.decode_wait_for_handoff_ps << ","
        << "\"decode_wait_after_handoff_ps\":" << summary.decode_wait_after_handoff_ps << ","
        << "\"max_decode_wait_for_handoff_ps\":" << summary.max_decode_wait_for_handoff_ps << ","
        << "\"max_decode_wait_after_handoff_ps\":" << summary.max_decode_wait_after_handoff_ps << ","
        << "\"dominant_runtime_handoff_request_id\":\"" << escape_json_string(summary.dominant_runtime_handoff_request_id) << "\","
        << "\"dominant_runtime_handoff_id\":\"" << escape_json_string(summary.dominant_runtime_handoff_id) << "\","
        << "\"dominant_handoff_request_id\":\"" << escape_json_string(summary.dominant_handoff_request_id) << "\","
        << "\"dominant_handoff_phase_id\":\"" << escape_json_string(summary.dominant_handoff_phase_id) << "\","
        << "\"dominant_handoff_domain_id\":\"" << escape_json_string(summary.dominant_handoff_domain_id) << "\","
        << "\"dominant_handoff_id\":\"" << escape_json_string(summary.dominant_handoff_id) << "\","
        << "\"dominant_source_placement_group_id\":\"" << escape_json_string(summary.dominant_source_placement_group_id) << "\","
        << "\"dominant_destination_placement_group_id\":\"" << escape_json_string(summary.dominant_destination_placement_group_id) << "\""
        << "}";
    return out.str();
}

std::string fidelity_resolution_record_to_json(const FidelityResolutionRecord& record) {
    std::ostringstream out;
    out << "{"
        << "\"subsystem\":\"" << escape_json_string(record.subsystem) << "\","
        << "\"requested_fidelity\":\"" << escape_json_string(record.requested_fidelity) << "\","
        << "\"actual_fidelity\":\"" << escape_json_string(record.actual_fidelity) << "\","
        << "\"resolution\":\"" << escape_json_string(record.resolution) << "\","
        << "\"state\":\"" << escape_json_string(record.state) << "\","
        << "\"downgraded\":" << (record.downgraded ? "true" : "false") << ","
        << "\"fallback\":" << (record.fallback ? "true" : "false") << ","
        << "\"not_covered\":" << (record.not_covered ? "true" : "false") << ","
        << "\"expected_absence\":" << (record.expected_absence ? "true" : "false") << ","
        << "\"claim_scope_impact\":\"" << escape_json_string(record.claim_scope_impact) << "\","
        << "\"detail\":\"" << escape_json_string(record.detail) << "\""
        << "}";
    return out.str();
}

std::string resource_boundary_evidence_to_json(const ResourceBoundaryEvidenceSummary& summary) {
    std::ostringstream out;
    out << "{"
        << "\"source_subsystem\":\"" << escape_json_string(summary.source_subsystem) << "\","
        << "\"trace_kind\":\"" << escape_json_string(summary.trace_kind) << "\","
        << "\"evidence_count\":" << summary.evidence_count << ","
        << "\"total_bytes\":" << summary.total_bytes << ","
        << "\"peak_bytes\":" << summary.peak_bytes << ","
        << "\"total_estimated_latency_us\":" << format_ratio(summary.total_estimated_latency_us) << ","
        << "\"max_estimated_latency_us\":" << format_ratio(summary.max_estimated_latency_us) << ","
        << "\"dominant_evidence_id\":\"" << escape_json_string(summary.dominant_evidence_id) << "\","
        << "\"dominant_operation\":\"" << escape_json_string(summary.dominant_operation) << "\","
        << "\"dominant_profile\":\"" << escape_json_string(summary.dominant_profile) << "\""
        << "}";
    return out.str();
}

std::string resolve_resource_boundary_evidence_tier(const TraceProvenance& provenance) {
    if (is_held_out_metric_lane(provenance)) {
        return "held_out_resource_boundary_evidence";
    }
    switch (provenance.source_mode) {
        case TraceSourceMode::RealTrace:
            return "real_trace_resource_boundary_evidence";
        case TraceSourceMode::SyntheticTrace:
            return "synthetic_resource_boundary_evidence";
        case TraceSourceMode::CompatibilityHarnessTrace:
            return "compatibility_resource_boundary_evidence";
        case TraceSourceMode::Unknown:
            break;
    }
    return "unknown_resource_boundary_evidence";
}


const RequestMetricsRecord* find_request_metrics(const MetricsReport& report, const std::string& request_id) {
    for (const auto& record : report.request_metrics) {
        if (record.request_id == request_id) {
            return &record;
        }
    }
    return nullptr;
}

const FabricRequestContributionRecord* find_request_fabric_contribution(
    const MetricsReport& report,
    const std::string& request_id) {
    for (const auto& record : report.system_metrics.request_fabric_contributions) {
        if (record.request_id == request_id) {
            return &record;
        }
    }
    return nullptr;
}

const FabricPhaseContributionRecord* select_dominant_request_fabric_phase(
    const MetricsReport& report,
    const std::string& request_id) {
    const FabricPhaseContributionRecord* selected = nullptr;
    for (const auto& record : report.system_metrics.phase_fabric_contributions) {
        if (record.request_id != request_id) {
            continue;
        }
        if (selected == nullptr) {
            selected = &record;
            continue;
        }
        const double selected_delay = selected->queue_delay_us + selected->congestion_delay_us;
        const double current_delay = record.queue_delay_us + record.congestion_delay_us;
        if (current_delay > selected_delay ||
            (current_delay == selected_delay && record.busy_time_ps > selected->busy_time_ps)) {
            selected = &record;
        }
    }
    return selected;
}

const FabricPhaseContributionRecord* select_dominant_pd_handoff_phase(
    const MetricsReport& report,
    const std::string& request_id) {
    const FabricPhaseContributionRecord* selected = nullptr;
    for (const auto& record : report.system_metrics.phase_fabric_contributions) {
        if (record.request_id != request_id || !is_pd_handoff_phase(record)) {
            continue;
        }
        if (selected == nullptr) {
            selected = &record;
            continue;
        }
        const double selected_score = selected->memory_latency_us + selected->queue_delay_us + selected->congestion_delay_us;
        const double current_score = record.memory_latency_us + record.queue_delay_us + record.congestion_delay_us;
        if (current_score > selected_score ||
            (current_score == selected_score && record.busy_time_ps > selected->busy_time_ps)) {
            selected = &record;
        }
    }
    return selected;
}

const FabricDomainUtilizationRecord* select_busiest_fabric_domain(const MetricsReport& report) {
    const FabricDomainUtilizationRecord* selected = nullptr;
    for (const auto& record : report.system_metrics.fabric_domain_utilization) {
        if (selected == nullptr || record.utilization_ratio > selected->utilization_ratio) {
            selected = &record;
        }
    }
    return selected;
}

void finalize_attribution_ranking(TailCauseChainReport& report,
                                  std::vector<TailAttributionRankRecord> candidates) {
    candidates.erase(
        std::remove_if(candidates.begin(),
                       candidates.end(),
                       [](const TailAttributionRankRecord& record) {
                           return record.score_ps <= 0.0;
                       }),
        candidates.end());
    std::stable_sort(candidates.begin(),
                     candidates.end(),
                     [](const TailAttributionRankRecord& lhs,
                        const TailAttributionRankRecord& rhs) {
                         return lhs.score_ps > rhs.score_ps;
                     });
    double total_score_ps = 0.0;
    for (const auto& record : candidates) {
        total_score_ps += record.score_ps;
    }
    for (size_t index = 0; index < candidates.size(); ++index) {
        candidates[index].rank = static_cast<uint64_t>(index + 1);
        if (total_score_ps > 0.0) {
            candidates[index].share = candidates[index].score_ps / total_score_ps;
        }
        report.attribution_ranking.push_back(candidates[index]);
    }
}

void append_missing_generated_attribution_nodes(TailCauseChainReport& report) {
    for (const auto& record : report.attribution_ranking) {
        const bool has_cause =
            std::any_of(report.cause_chain.begin(), report.cause_chain.end(),
                        [&record](const TailCauseChainLink& link) {
                            return link.subsystem == record.subsystem &&
                                   link.cause_code == record.component_code;
                        });
        const bool has_factor =
            std::any_of(report.contributing_factors.begin(), report.contributing_factors.end(),
                        [&record](const TailContributingFactor& factor) {
                            return factor.subsystem == record.subsystem &&
                                   factor.factor_code == record.component_code;
                        });
        if (has_cause || has_factor) {
            continue;
        }

        TailContributingFactor factor;
        factor.subsystem = record.subsystem;
        factor.factor_code = record.component_code;
        factor.detail = record.detail + " Ranked evidence: " + record.evidence_link + ".";
        factor.score = record.score_ps;
        report.contributing_factors.push_back(factor);
    }
}

} // namespace

std::string to_json(const StructuredSubjectRef& subject) {
    std::ostringstream out;
    out << "{\"kind\":\"" << escape_json_string(subject.kind) << "\",\"id\":\""
        << escape_json_string(subject.id) << "\"";
    const auto append = [&out](const char* name, const std::string& value) {
        if (!value.empty()) {
            out << ",\"" << name << "\":\"" << escape_json_string(value) << "\"";
        }
    };
    append("request_id", subject.request_id);
    append("phase_id", subject.phase_id);
    append("memory_event_id", subject.memory_event_id);
    append("device_task_id", subject.device_task_id);
    append("collective_id", subject.collective_id);
    append("cause_id", subject.cause_id);
    append("attribution_id", subject.attribution_id);
    append("stage_id", subject.stage_id);
    append("check_id", subject.check_id);
    append("candidate_id", subject.candidate_id);
    append("fabric_domain_id", subject.fabric_domain_id);
    append("objective_id", subject.objective_id);
    append("knob_id", subject.knob_id);
    append("backend_run_instance_id", subject.backend_run_instance_id);
    out << "}";
    return out.str();
}

std::string to_json(const StructuredEvidenceRef& evidence) {
    std::ostringstream out;
    out << "{\"run_id\":\"" << escape_json_string(evidence.run_id) << "\","
        << "\"artifact_id\":\"" << escape_json_string(evidence.artifact_id) << "\","
        << "\"schema_identity\":\"" << escape_json_string(evidence.schema_identity) << "\","
        << "\"json_pointer\":\"" << escape_json_string(evidence.json_pointer) << "\","
        << "\"availability\":\"" << escape_json_string(evidence.availability) << "\","
        << "\"subject\":" << to_json(evidence.subject) << "}";
    return out.str();
}

std::string to_string(SubsystemId subsystem) {
    switch (subsystem) {
        case SubsystemId::S0: return "S0";
        case SubsystemId::S1: return "S1";
        case SubsystemId::S2: return "S2";
        case SubsystemId::S3: return "S3";
        case SubsystemId::S4: return "S4";
        case SubsystemId::S5: return "S5";
        case SubsystemId::S6: return "S6";
        case SubsystemId::S7: return "S7";
        case SubsystemId::S8: return "S8";
        case SubsystemId::S9: return "S9";
    }
    return "S6";
}

std::string to_string(ExecutionMode mode) {
    return mode == ExecutionMode::Real ? "real" : "dev";
}

std::string to_string(TraceSourceMode mode) {
    switch (mode) {
        case TraceSourceMode::RealTrace: return "real_trace";
        case TraceSourceMode::SyntheticTrace: return "synthetic_trace";
        case TraceSourceMode::CompatibilityHarnessTrace: return "compatibility_harness_trace";
        case TraceSourceMode::Unknown: break;
    }
    return "unknown";
}

std::string to_string(CalibrationLevel level) {
    switch (level) {
        case CalibrationLevel::Uncalibrated: return "uncalibrated";
        case CalibrationLevel::PartiallyCalibrated: return "partially_calibrated";
        case CalibrationLevel::Calibrated: return "calibrated";
        case CalibrationLevel::HeldOutValidated: return "held_out_validated";
        case CalibrationLevel::Unknown: break;
    }
    return "unknown";
}

std::string to_string(AllowedClaimScope scope) {
    switch (scope) {
        case AllowedClaimScope::Exploratory: return "exploratory";
        case AllowedClaimScope::Comparative: return "comparative";
        case AllowedClaimScope::CalibratedPrediction: return "calibrated_prediction";
        case AllowedClaimScope::HeldOutValidation: return "held_out_validation";
        case AllowedClaimScope::Unknown: break;
    }
    return "unknown";
}

std::string to_string(RuntimeEventKind kind) {
    switch (kind) {
        case RuntimeEventKind::Arrival: return "arrival";
        case RuntimeEventKind::Admit: return "admit";
        case RuntimeEventKind::BatchIssue: return "batch_issue";
        case RuntimeEventKind::DecodeStep: return "decode_step";
        case RuntimeEventKind::KVHandoffReady: return "kv_handoff_ready";
        case RuntimeEventKind::KVSwapReady:
            return "kv_swap_ready";
        case RuntimeEventKind::MemoryBackpressure: return "memory_backpressure";
        case RuntimeEventKind::FabricBackpressure: return "fabric_backpressure";
        case RuntimeEventKind::KVGrow: return "kv_grow";
        case RuntimeEventKind::Complete: return "complete";
        case RuntimeEventKind::Reject: return "reject";
    }
    return "arrival";
}

S3MemoryEventSummary summarize(const S3MemoryTrace& trace) {
    S3MemoryEventSummary summary;
    summary.total_events = static_cast<uint64_t>(trace.events.size());
    if (trace.events.empty()) {
        return summary;
    }

    summary.has_events = true;
    summary.dependencies_ordered = true;
    std::map<std::string, size_t> event_order;

    for (size_t index = 0; index < trace.events.size(); ++index) {
        const auto& event = trace.events[index];
        if (!event.event_id.empty()) {
            event_order[event.event_id] = index;
        }

        if (event.operation == "kv_allocation") {
            summary.kv_allocation_events += 1;
        } else if (event.operation == "kv_growth") {
            summary.kv_growth_events += 1;
        } else if (event.operation == "kv_handoff") {
            summary.kv_handoff_events += 1;
        } else if (event.operation == "kv_eviction") {
            summary.kv_eviction_events += 1;
        }

        summary.total_kv_tokens += event.kv_tokens;
        summary.total_kv_pages += event.kv_page_count;
        summary.total_memory_bytes += event.memory_bytes;
        summary.total_estimated_latency_us += event.estimated_latency_us;
        summary.evicted_request_count += static_cast<uint64_t>(event.evicted_request_ids.size());
        if (event.kv_pressure_ratio > 0.0) {
            summary.pressure_signal_events += 1;
            summary.max_kv_pressure_ratio = std::max(summary.max_kv_pressure_ratio, event.kv_pressure_ratio);
        }
        if (event.page_contention_ratio > 0.0) {
            summary.page_contention_events += 1;
            summary.max_page_contention_ratio =
                std::max(summary.max_page_contention_ratio, event.page_contention_ratio);
        }

        if (event.dependency_event_id.empty()) {
            continue;
        }

        summary.dependency_linked_events += 1;
        const auto dependency_it = event_order.find(event.dependency_event_id);
        if (dependency_it == event_order.end() || dependency_it->second >= index) {
            summary.dependencies_ordered = false;
        }
    }

    summary.has_pressure_timing_evidence = summary.pressure_signal_events > 0 &&
        summary.max_kv_pressure_ratio > 0.0;
    summary.has_eviction_timing_evidence = summary.kv_eviction_events > 0 &&
        summary.evicted_request_count > 0 &&
        summary.total_estimated_latency_us > 0.0;
    summary.has_page_contention_evidence = summary.page_contention_events > 0 &&
        summary.total_kv_pages > 0;
    summary.has_des_event_evidence = summary.has_events &&
        summary.dependencies_ordered &&
        summary.dependency_linked_events > 0;
    return summary;
}

S4DeviceTaskSummary summarize(const S4DeviceTrace& trace) {
    S4DeviceTaskSummary summary;
    summary.total_tasks = static_cast<uint64_t>(trace.tasks.size());
    if (trace.tasks.empty()) {
        return summary;
    }

    summary.has_tasks = true;
    summary.dependencies_ordered = true;
    std::map<std::string, size_t> task_order;

    for (size_t index = 0; index < trace.tasks.size(); ++index) {
        const auto& task = trace.tasks[index];
        if (!task.task_id.empty()) {
            task_order[task.task_id] = index;
        }

        if (task.execution_phase == "prefill" || task.operation_type == "prefill") {
            summary.prefill_tasks += 1;
        } else if (task.execution_phase == "decode" || task.operation_type == "decode") {
            summary.decode_tasks += 1;
        }
        if (!task.device_profile.empty()) {
            summary.tasks_with_device_profile += 1;
        }
        if (!task.stream_id.empty()) {
            summary.stream_annotated_tasks += 1;
        }
        if (task.occupancy_ratio > 0.0) {
            summary.occupancy_signal_tasks += 1;
            summary.max_occupancy_ratio = std::max(summary.max_occupancy_ratio, task.occupancy_ratio);
        }
        if (task.contention_delay_us > 0.0) {
            summary.contention_delay_tasks += 1;
            summary.total_contention_delay_us += task.contention_delay_us;
        }

        summary.total_input_bytes += task.input_bytes;
        summary.total_estimated_latency_us += task.estimated_latency_us;

        if (task.dependency_task_id.empty()) {
            continue;
        }

        summary.dependency_linked_tasks += 1;
        const auto dependency_it = task_order.find(task.dependency_task_id);
        if (dependency_it == task_order.end() || dependency_it->second >= index) {
            summary.dependencies_ordered = false;
        }
    }

    summary.has_stream_occupancy_evidence = summary.stream_annotated_tasks > 0 &&
        summary.occupancy_signal_tasks > 0 &&
        summary.max_occupancy_ratio > 0.0;
    summary.has_contention_delay_evidence = summary.contention_delay_tasks > 0 &&
        summary.total_contention_delay_us > 0.0;
    summary.has_des_task_evidence = summary.has_tasks &&
        summary.dependencies_ordered &&
        summary.dependency_linked_tasks > 0 &&
        summary.total_estimated_latency_us > 0.0;
    return summary;
}

S5CollectivePhaseSummary summarize(const S5CollectiveTrace& trace) {
    S5CollectivePhaseSummary summary;
    summary.total_phases = static_cast<uint64_t>(trace.phases.size());
    if (trace.phases.empty()) {
        return summary;
    }

    summary.has_phases = true;
    summary.dependencies_ordered = true;
    std::map<std::string, size_t> phase_order;

    for (size_t index = 0; index < trace.phases.size(); ++index) {
        const auto& phase = trace.phases[index];
        if (!phase.phase_id.empty()) {
            phase_order[phase.phase_id] = index;
        }

        if (phase.collective_type == "AllGather") {
            summary.allgather_phases += 1;
        } else if (phase.collective_type == "AllReduce") {
            summary.allreduce_phases += 1;
        }
        if (phase.participants.size() > 1 || phase.tp_degree > 1) {
            summary.multi_participant_phases += 1;
        }
        summary.total_message_size_bytes += phase.message_size_bytes;

        if (phase.dependency_phase_id.empty()) {
            continue;
        }

        summary.dependency_linked_phases += 1;
        const auto dependency_it = phase_order.find(phase.dependency_phase_id);
        if (dependency_it == phase_order.end() || dependency_it->second >= index) {
            summary.dependencies_ordered = false;
        }
    }

    summary.has_des_phase_evidence = summary.has_phases &&
        summary.dependencies_ordered &&
        summary.dependency_linked_phases > 0 &&
        summary.total_message_size_bytes > 0;
    return summary;
}

S1RuntimeEventSummary summarize(const S1RuntimeEventTrace& trace) {
    S1RuntimeEventSummary summary;
    summary.total_events = static_cast<uint64_t>(trace.events.size());
    if (trace.events.empty()) {
        return summary;
    }

    summary.has_events = true;
    summary.monotonic_time_order = true;
    summary.contiguous_logical_steps = true;
    summary.first_event_time_ps = trace.events.front().event_time_ps;
    summary.last_event_time_ps = trace.events.front().event_time_ps;

    uint64_t previous_event_time_ps = trace.events.front().event_time_ps;
    uint64_t expected_logical_step = 0;
    bool first_event = true;
    for (const auto& event : trace.events) {
        if (!first_event && event.event_time_ps < previous_event_time_ps) {
            summary.monotonic_time_order = false;
        }
        previous_event_time_ps = event.event_time_ps;
        if (event.logical_step != expected_logical_step) {
            summary.contiguous_logical_steps = false;
        }
        expected_logical_step += 1;
        first_event = false;
        switch (event.kind) {
            case RuntimeEventKind::Arrival: summary.arrival_events += 1; break;
            case RuntimeEventKind::Admit:
                summary.admit_events += 1;
                summary.scheduling_decision_events += 1;
                break;
            case RuntimeEventKind::Reject:
                summary.reject_events += 1;
                summary.scheduling_decision_events += 1;
                summary.reject_reason_counts[event.detail] += 1;
                break;
            case RuntimeEventKind::BatchIssue:
                summary.batch_issue_events += 1;
                summary.scheduling_decision_events += 1;
                break;
            case RuntimeEventKind::DecodeStep: summary.decode_step_events += 1; break;
            case RuntimeEventKind::KVSwapReady:
                summary.kv_swap_ready_events += 1;
                summary.scheduling_decision_events += 1;
                break;
            case RuntimeEventKind::KVHandoffReady:
                summary.kv_handoff_ready_events += 1;
                summary.scheduling_decision_events += 1;
                break;
            case RuntimeEventKind::MemoryBackpressure:
                summary.memory_backpressure_events += 1;
                summary.scheduling_decision_events += 1;
                break;
            case RuntimeEventKind::FabricBackpressure:
                summary.fabric_backpressure_events += 1;
                summary.scheduling_decision_events += 1;
                if (!summary.has_fabric_backpressure_policy_recommendation) {
                    const std::string recommended_scheduler =
                        detail_field_value(event.detail, "recommended_scheduler");
                    const std::string recommended_action =
                        detail_field_value(event.detail, "recommended_action");
                    if (!recommended_scheduler.empty() && !recommended_action.empty()) {
                        summary.has_fabric_backpressure_policy_recommendation = true;
                        summary.fabric_backpressure_recommended_scheduler = recommended_scheduler;
                        summary.fabric_backpressure_recommended_action = recommended_action;
                        summary.fabric_backpressure_recommended_prefill_batch_limit =
                            detail_uint64_field_value(event.detail, "recommended_prefill_batch_limit");
                    }
                }
                break;
            case RuntimeEventKind::KVGrow: summary.kv_grow_events += 1; break;
            case RuntimeEventKind::Complete: summary.complete_events += 1; break;
        }

        if (event.event_time_ps < summary.first_event_time_ps) {
            summary.first_event_time_ps = event.event_time_ps;
        }
        if (event.event_time_ps > summary.last_event_time_ps) {
            summary.last_event_time_ps = event.event_time_ps;
        }
        if (event.active_requests > summary.peak_active_requests) {
            summary.peak_active_requests = event.active_requests;
        }
    }

    summary.has_des_ordering_evidence = summary.has_events &&
        summary.monotonic_time_order &&
        summary.contiguous_logical_steps &&
        summary.scheduling_decision_events > 0;
    summary.has_memory_pressure_feedback_evidence = summary.memory_backpressure_events > 0 &&
        summary.monotonic_time_order &&
        summary.contiguous_logical_steps;
    summary.has_fabric_backpressure_feedback_evidence = summary.fabric_backpressure_events > 0 &&
        summary.monotonic_time_order &&
        summary.contiguous_logical_steps;

    return summary;
}

std::map<std::string, S1RuntimeRequestSummary> summarize_by_request(const S1RuntimeEventTrace& trace) {
    std::map<std::string, S1RuntimeRequestSummary> summaries;
    std::map<std::string, std::vector<std::string>> batch_requests;

    for (const auto& event : trace.events) {
        if (event.batch_id.empty()) {
            continue;
        }
        auto& requests = batch_requests[event.batch_id];
        const auto add_request = [&](const std::string& id) {
            if (!id.empty() && std::find(requests.begin(), requests.end(), id) == requests.end()) {
                requests.push_back(id);
            }
        };
        add_request(event.request_id);
        for (const auto& id : event.batch_request_ids) {
            add_request(id);
        }
    }

    for (const auto& event : trace.events) {
        if (event.kind == RuntimeEventKind::BatchIssue && !event.batch_request_ids.empty()) {
            // Explicit membership is authoritative, even when the event also has
            // an owner. Do not infer extra members from another event's owner.
            std::set<std::string> members(event.batch_request_ids.begin(), event.batch_request_ids.end());
            for (const auto& id : members) {
                if (id.empty()) {
                    continue;
                }
                auto& summary = summaries[id];
                summary.request_id = id;
                if (summary.batch_issue_count == 0) {
                    summary.first_batch_issue_time_ps = event.event_time_ps;
                }
                ++summary.batch_issue_count;
            }
            continue;
        }
        if (!event.request_id.empty()) {
            auto& summary = summaries[event.request_id];
            summary.request_id = event.request_id;
            summary.final_kv_tokens = event.kv_tokens;

            switch (event.kind) {
                case RuntimeEventKind::Arrival:
                    if (!summary.arrived) {
                        summary.arrival_time_ps = event.event_time_ps;
                    }
                    summary.arrived = true;
                    break;
                case RuntimeEventKind::Admit:
                    if (!summary.admitted) {
                        summary.admit_time_ps = event.event_time_ps;
                    }
                    summary.admitted = true;
                    break;
                case RuntimeEventKind::DecodeStep:
                    summary.decode_step_count += 1;
                    if (!summary.has_first_token_time) {
                        summary.first_token_time_ps = event.event_time_ps;
                        summary.has_first_token_time = true;
                    }
                    break;
                case RuntimeEventKind::KVSwapReady:
                    break;
                case RuntimeEventKind::KVHandoffReady:
                    summary.kv_handoff_ready_time_ps = event.event_time_ps;
                    summary.kv_handoff_id = event.detail;
                    break;
                case RuntimeEventKind::MemoryBackpressure:
                case RuntimeEventKind::FabricBackpressure:
                    break;
                case RuntimeEventKind::KVGrow:
                    summary.kv_grow_count += 1;
                    break;
                case RuntimeEventKind::Complete:
                    summary.completed = true;
                    summary.completion_time_ps = event.event_time_ps;
                    summary.final_kv_tokens = event.kv_tokens;
                    if (!summary.has_first_token_time) {
                        summary.first_token_time_ps = event.event_time_ps;
                        summary.has_first_token_time = true;
                    }
                    break;
                case RuntimeEventKind::Reject:
                    summary.rejected = true;
                    summary.reject_reason = event.detail;
                    break;
                case RuntimeEventKind::BatchIssue:
                    if (summary.batch_issue_count == 0) {
                        summary.first_batch_issue_time_ps = event.event_time_ps;
                    }
                    summary.batch_issue_count += 1;
                    break;
            }
            continue;
        }

        if (event.kind != RuntimeEventKind::BatchIssue || event.batch_id.empty()) {
            continue;
        }
        auto batch_it = batch_requests.find(event.batch_id);
        if (batch_it == batch_requests.end()) {
            continue;
        }
        for (const auto& request_id : batch_it->second) {
            auto& summary = summaries[request_id];
            summary.request_id = request_id;
            if (summary.batch_issue_count == 0) {
                summary.first_batch_issue_time_ps = event.event_time_ps;
            }
            summary.batch_issue_count += 1;
        }
    }

    return summaries;
}

TailCauseChainReport build_tail_cause_chain_report(
    const S1RuntimeEventTrace& trace,
    const S1RuntimeEventSummary& summary,
    const std::map<std::string, S1RuntimeRequestSummary>& request_summaries,
    const ResourceConvergenceReport* resource_convergence_report,
    const MetricsReport* metrics_report) {
    TailCauseChainReport report;
    report.trace_name = trace.trace_name;
    report.report_id = trace.trace_name.empty() ? "tail-cause-report" : trace.trace_name + "-tail-cause";
    report.symptom = "tail_latency";
    report.explained_entity_kind = "request";
    report.validation_links.push_back("S1RuntimeEventSummary");

    if (!summary.has_events) {
        report.explained_entity_id = "unavailable";
        report.unresolved_gaps.push_back("No runtime events were available to explain tail behavior.");
        return report;
    }

    report.observation_start_time_ps = summary.first_event_time_ps;
    report.observation_end_time_ps = summary.last_event_time_ps;

    const S1RuntimeRequestSummary* tail_request = select_tail_request(request_summaries);
    if (tail_request == nullptr) {
        report.explained_entity_id = "unavailable";
        report.confidence = 0.10;
        report.completeness = 0.10;
        report.unresolved_gaps.push_back("No completed or rejected request was available for request-level tail attribution.");
        report.unresolved_gaps.push_back("S4 and S6 timing are not yet closed into a unified request-level explanation chain.");
        return report;
    }

    report.explained_entity_id = tail_request->request_id;
    if (tail_request->rejected) {
        report.symptom = "tail_rejection";
    }

    std::vector<TailAttributionRankRecord> ranking_candidates;
    const FabricRequestContributionRecord* selected_request_fabric = nullptr;
    const FabricPhaseContributionRecord* selected_dominant_phase = nullptr;
    uint64_t runtime_batching_delay_ps = 0;

    if (metrics_report != nullptr) {
        report.metric_evidence_links.push_back("MetricsReport:" + metrics_report->report_id);
        report.metric_evidence_links.push_back(
            "MetricsReport:fidelity_control:requested_tier=" + metrics_report->requested_tier +
            ":state=" + metrics_report->requested_tier_state);
        report.metric_evidence_links.push_back(
            "MetricsReport:fidelity_control:des_contract_state=" + metrics_report->des_contract_state);
        if (!metrics_report->unsupported_reason.empty()) {
            report.metric_evidence_links.push_back(
                "MetricsReport:fidelity_control:unsupported_reason=" + metrics_report->unsupported_reason);
        }
        report.metric_evidence_links.push_back(
            "MetricsReport:tail_latency_summary:end_to_end_latency_ps:p95=" +
            std::to_string(metrics_report->end_to_end_latency_distribution.p95_ps) +
            ":p99=" +
            std::to_string(metrics_report->end_to_end_latency_distribution.p99_ps));
        const RequestMetricsRecord* request_metrics =
            find_request_metrics(*metrics_report, tail_request->request_id);
        if (request_metrics != nullptr) {
            report.metric_evidence_links.push_back(
                "MetricsReport:request=" + request_metrics->request_id +
                ":end_to_end_latency_ps=" +
                std::to_string(request_metrics->end_to_end_latency_ps) +
                ":ttft_ps=" +
                std::to_string(request_metrics->ttft_ps) +
                ":tpot_ps=" +
                std::to_string(request_metrics->tpot_ps));
            if (request_metrics->status == "completed") {
                TailContributingFactor factor;
                factor.subsystem = SubsystemId::S9;
                factor.factor_code = "tail_metric_position";
                factor.detail =
                    "Selected tail request latency is tied to the metrics report distribution: end_to_end_latency_ps=" +
                    std::to_string(request_metrics->end_to_end_latency_ps) +
                    ", p95_ps=" +
                    std::to_string(metrics_report->end_to_end_latency_distribution.p95_ps) +
                    ", p99_ps=" +
                    std::to_string(metrics_report->end_to_end_latency_distribution.p99_ps) + ".";
                factor.score = static_cast<double>(request_metrics->end_to_end_latency_ps);
                report.contributing_factors.push_back(factor);
            }
        } else {
            report.unresolved_gaps.push_back(
                "MetricsReport was available, but the selected tail request was not found in request_metrics.");
        }
        const FabricRequestContributionRecord* request_fabric =
            find_request_fabric_contribution(*metrics_report, tail_request->request_id);
        selected_request_fabric = request_fabric;
        if (request_fabric != nullptr) {
            report.metric_evidence_links.push_back(
                "MetricsReport:request_fabric=" + request_fabric->request_id +
                ":record_count=" +
                std::to_string(request_fabric->record_count) +
                ":queue_delay_us=" +
                format_ratio(request_fabric->queue_delay_us) +
                ":congestion_delay_us=" +
                format_ratio(request_fabric->congestion_delay_us) +
                ":dominant_domain=" +
                request_fabric->dominant_domain_id +
                ":dominant_phase=" +
                request_fabric->dominant_phase_id +
                ":dominant_delay_kind=" +
                request_fabric->dominant_delay_kind);

            TailContributingFactor factor;
            factor.subsystem = SubsystemId::S6;
            factor.factor_code = "request_fabric_delay_split";
            factor.detail =
                "Selected tail request has Fabric contribution record_count=" +
                std::to_string(request_fabric->record_count) +
                ", queue_delay_us=" +
                format_ratio(request_fabric->queue_delay_us) +
                ", congestion_delay_us=" +
                format_ratio(request_fabric->congestion_delay_us) +
                ", dominant_domain=" +
                request_fabric->dominant_domain_id +
                ", dominant_phase=" +
                request_fabric->dominant_phase_id +
                ", dominant_delay_kind=" +
                request_fabric->dominant_delay_kind + ".";
            factor.score = request_fabric->queue_delay_us + request_fabric->congestion_delay_us;
            report.contributing_factors.push_back(factor);

            const FabricPhaseContributionRecord* dominant_phase =
                select_dominant_request_fabric_phase(*metrics_report, tail_request->request_id);
            selected_dominant_phase = dominant_phase;
            if (dominant_phase != nullptr) {
                report.metric_evidence_links.push_back(
                    "MetricsReport:request_fabric_phase=" + dominant_phase->request_id +
                    ":phase=" +
                    dominant_phase->phase_id +
                    ":collective=" +
                    dominant_phase->collective_id +
                    ":domain=" +
                    dominant_phase->domain_id +
                    ":queue_delay_us=" +
                    format_ratio(dominant_phase->queue_delay_us) +
                    ":congestion_delay_us=" +
                    format_ratio(dominant_phase->congestion_delay_us) +
                    ":memory_status=" +
                    dominant_phase->memory_match_status +
                    ":device_status=" +
                    dominant_phase->device_match_status +
                    ":resource_status=" +
                    dominant_phase->resource_convergence_status +
                    ":dominant_delay_kind=" +
                    dominant_phase->dominant_delay_kind);

                TailContributingFactor phase_factor;
                phase_factor.subsystem = SubsystemId::S6;
                phase_factor.factor_code = "request_fabric_phase_hotspot";
                phase_factor.detail =
                    "Selected tail request's dominant Fabric phase " +
                    dominant_phase->phase_id +
                    " on domain " +
                    dominant_phase->domain_id +
                    " had queue_delay_us=" +
                    format_ratio(dominant_phase->queue_delay_us) +
                    ", congestion_delay_us=" +
                    format_ratio(dominant_phase->congestion_delay_us) +
                    ", memory_match_status=" +
                    dominant_phase->memory_match_status +
                    ", memory_latency_us=" +
                    format_ratio(dominant_phase->memory_latency_us) +
                    ", device_match_status=" +
                    dominant_phase->device_match_status +
                    ", device_latency_us=" +
                    format_ratio(dominant_phase->device_latency_us) +
                    ", resource_convergence_status=" +
                    dominant_phase->resource_convergence_status +
                    ", dominant_delay_kind=" +
                    dominant_phase->dominant_delay_kind + ".";
                phase_factor.score = dominant_phase->queue_delay_us + dominant_phase->congestion_delay_us;
                report.contributing_factors.push_back(phase_factor);
            } else {
                report.unresolved_gaps.push_back(
                    "MetricsReport did not include phase-level Fabric contribution for the selected tail request.");
            }
        } else {
            report.unresolved_gaps.push_back(
                "MetricsReport did not include a request-level Fabric contribution for the selected tail request.");
        }
        const FabricPhaseContributionRecord* pd_handoff_phase =
            select_dominant_pd_handoff_phase(*metrics_report, tail_request->request_id);
        if (pd_handoff_phase != nullptr) {
            report.metric_evidence_links.push_back(
                "MetricsReport:pd_handoff=request=" + pd_handoff_phase->request_id +
                ":phase=" +
                pd_handoff_phase->phase_id +
                ":handoff_id=" +
                (pd_handoff_phase->pd_handoff_id.empty()
                     ? pd_handoff_phase->collective_id
                     : pd_handoff_phase->pd_handoff_id) +
                ":memory_latency_us=" +
                format_ratio(pd_handoff_phase->memory_latency_us) +
                ":queue_delay_us=" +
                format_ratio(pd_handoff_phase->queue_delay_us) +
                ":congestion_delay_us=" +
                format_ratio(pd_handoff_phase->congestion_delay_us));

            TailContributingFactor factor;
            factor.subsystem = SubsystemId::S3;
            factor.factor_code = "pd_kv_handoff_latency";
            factor.detail =
                "Selected tail request includes PD KV handoff phase " +
                pd_handoff_phase->phase_id +
                " on Fabric domain " +
                pd_handoff_phase->domain_id +
                " with memory_latency_us=" +
                format_ratio(pd_handoff_phase->memory_latency_us) +
                ", queue_delay_us=" +
                format_ratio(pd_handoff_phase->queue_delay_us) +
                ", congestion_delay_us=" +
                format_ratio(pd_handoff_phase->congestion_delay_us) +
                ".";
            factor.score = pd_handoff_phase->memory_latency_us +
                           pd_handoff_phase->queue_delay_us +
                           pd_handoff_phase->congestion_delay_us;
            report.contributing_factors.push_back(factor);
        }
        if (metrics_report->system_metrics.pd_disaggregation.has_handoff_evidence) {
            const auto& pd_summary = metrics_report->system_metrics.pd_disaggregation;
            report.metric_evidence_links.push_back(
                "MetricsReport:pd_disaggregation:handoff_record_count=" +
                std::to_string(pd_summary.handoff_record_count) +
                ":handoff_latency_us=" +
                format_ratio(pd_summary.handoff_latency_us));
            if (pd_summary.handoff_ready_event_count > 0 &&
                pd_summary.dominant_runtime_handoff_request_id == tail_request->request_id) {
                report.metric_evidence_links.push_back(
                    "MetricsReport:pd_runtime_handoff=request=" +
                    pd_summary.dominant_runtime_handoff_request_id +
                    ":handoff_id=" +
                    pd_summary.dominant_runtime_handoff_id +
                    ":wait_for_handoff_ps=" +
                    std::to_string(pd_summary.max_decode_wait_for_handoff_ps) +
                    ":wait_after_handoff_ps=" +
                    std::to_string(pd_summary.max_decode_wait_after_handoff_ps));

                TailContributingFactor factor;
                factor.subsystem = SubsystemId::S1;
                factor.factor_code = "pd_runtime_handoff_wait";
                factor.detail =
                    "Selected tail request waited for PD KV handoff readiness before decode admission: wait_for_handoff_ps=" +
                    std::to_string(pd_summary.max_decode_wait_for_handoff_ps) +
                    ", wait_after_handoff_ps=" +
                    std::to_string(pd_summary.max_decode_wait_after_handoff_ps) +
                    ".";
                factor.score = static_cast<double>(pd_summary.max_decode_wait_for_handoff_ps +
                                                   pd_summary.max_decode_wait_after_handoff_ps) / 1000.0;
                report.contributing_factors.push_back(factor);
            }
        }
        if (metrics_report->system_metrics.has_fabric_timeline) {
            report.metric_evidence_links.push_back(
                "MetricsReport:system_summary:fabric_utilization_ratio=" +
                format_ratio(metrics_report->system_metrics.fabric_utilization_ratio) +
                ":active_domains=" +
                std::to_string(metrics_report->system_metrics.active_fabric_domain_count));
            const FabricDomainUtilizationRecord* busiest_domain =
                select_busiest_fabric_domain(*metrics_report);
            if (busiest_domain != nullptr) {
                report.metric_evidence_links.push_back(
                    "MetricsReport:system_summary:busiest_domain=" +
                    busiest_domain->domain_id +
                    ":utilization_ratio=" +
                    format_ratio(busiest_domain->utilization_ratio) +
                    ":queue_delay_us=" +
                    format_ratio(busiest_domain->queue_delay_us) +
                    ":congestion_delay_us=" +
                    format_ratio(busiest_domain->congestion_delay_us) +
                    ":record_count=" +
                    std::to_string(busiest_domain->record_count));

                TailContributingFactor factor;
                factor.subsystem = SubsystemId::S6;
                factor.factor_code = "fabric_domain_utilization_hotspot";
                factor.detail =
                    "Busiest Fabric domain " + busiest_domain->domain_id +
                    " had utilization_ratio=" +
                    format_ratio(busiest_domain->utilization_ratio) +
                    ", queue_delay_us=" +
                    format_ratio(busiest_domain->queue_delay_us) +
                    ", congestion_delay_us=" +
                    format_ratio(busiest_domain->congestion_delay_us) +
                    " across " +
                    std::to_string(busiest_domain->record_count) +
                    " execution record(s).";
                factor.score = busiest_domain->utilization_ratio;
                report.contributing_factors.push_back(factor);

                TailContributingFactor delay_factor;
                delay_factor.subsystem = SubsystemId::S6;
                if (busiest_domain->queue_delay_us >= busiest_domain->congestion_delay_us) {
                    delay_factor.factor_code = "fabric_domain_queue_delay";
                    delay_factor.detail =
                        "Queue delay dominates the busiest Fabric domain delay split: queue_delay_us=" +
                        format_ratio(busiest_domain->queue_delay_us) +
                        ", congestion_delay_us=" +
                        format_ratio(busiest_domain->congestion_delay_us) + ".";
                    delay_factor.score = busiest_domain->queue_delay_us;
                } else {
                    delay_factor.factor_code = "fabric_domain_congestion_delay";
                    delay_factor.detail =
                        "Congestion delay dominates the busiest Fabric domain delay split: congestion_delay_us=" +
                        format_ratio(busiest_domain->congestion_delay_us) +
                        ", queue_delay_us=" +
                        format_ratio(busiest_domain->queue_delay_us) + ".";
                    delay_factor.score = busiest_domain->congestion_delay_us;
                }
                report.contributing_factors.push_back(delay_factor);
            }
        } else {
            report.unresolved_gaps.push_back(
                "MetricsReport did not include a fabric timeline, so Fabric utilization could not support tail attribution.");
        }
    } else {
        report.unresolved_gaps.push_back(
            "MetricsReport was not attached, so the tail explanation cannot be tied to P95/P99 metric evidence.");
    }

    if (tail_request->admitted && tail_request->first_batch_issue_time_ps > tail_request->admit_time_ps) {
        TailCauseChainLink link;
        link.subsystem = SubsystemId::S1;
        link.cause_code = "runtime_batching_delay";
        link.title = "Runtime batching delay";
        link.start_time_ps = tail_request->admit_time_ps;
        link.end_time_ps = tail_request->first_batch_issue_time_ps;
        const uint64_t delay = tail_request->first_batch_issue_time_ps - tail_request->admit_time_ps;
        runtime_batching_delay_ps = delay;
        link.evidence =
            "Request waited " + std::to_string(delay) + " ps between admit and first batch issue.";
        report.cause_chain.push_back(link);

        TailContributingFactor factor;
        factor.subsystem = SubsystemId::S1;
        factor.factor_code = "queueing_window_ps";
        factor.detail = "Admit-to-batch delay for the selected tail request.";
        factor.score = static_cast<double>(delay);
        report.contributing_factors.push_back(factor);
    }

    if (tail_request->kv_grow_count > 0 || tail_request->reject_reason == "kv_capacity_exceeded") {
        TailCauseChainLink link;
        link.subsystem = SubsystemId::S3;
        link.cause_code = tail_request->rejected ? "kv_capacity_rejection" : "kv_growth_pressure";
        link.title = tail_request->rejected ? "KV capacity rejection" : "KV growth pressure";
        link.start_time_ps = tail_request->arrival_time_ps;
        link.end_time_ps = tail_request->completed ? tail_request->completion_time_ps : tail_request->arrival_time_ps;
        link.evidence = tail_request->rejected
            ? "Request was rejected with reason '" + tail_request->reject_reason + "'."
            : "Tail request grew KV state " + std::to_string(tail_request->kv_grow_count) + " times.";
        report.cause_chain.push_back(link);

        TailContributingFactor factor;
        factor.subsystem = SubsystemId::S3;
        factor.factor_code = tail_request->rejected ? "kv_reject_reason" : "kv_growth_count";
        factor.detail = tail_request->rejected ? tail_request->reject_reason : "Observed KV growth events on the tail request.";
        factor.score = tail_request->rejected ? 1.0 : static_cast<double>(tail_request->kv_grow_count);
        report.contributing_factors.push_back(factor);
    }

    const bool has_resource_convergence = resource_convergence_report != nullptr;
    const bool resource_convergence_complete =
        has_resource_convergence && resource_convergence_report->complete();

    if (has_resource_convergence) {
        report.resource_evidence_links.push_back(
            "ResourceConvergenceReport:collective_phases=" +
            std::to_string(resource_convergence_report->collective_phase_count));
        report.resource_evidence_links.push_back(
            "ResourceConvergenceReport:converged_requests=" +
            std::to_string(resource_convergence_report->converged_request_count));
    }

    const bool has_fabric_records =
        metrics_report == nullptr || metrics_report->system_metrics.fabric_record_count > 0;
    if (tail_request->batch_issue_count > 0 && has_fabric_records) {
        TailCauseChainLink link;
        link.subsystem = SubsystemId::S6;
        link.cause_code = resource_convergence_complete
            ? "fabric_realization_with_resource_semantics"
            : "fabric_realization_pending_closure";
        link.title = resource_convergence_complete
            ? "Fabric realization with resource evidence"
            : "Fabric realization observed but not yet fully closed";
        link.start_time_ps = tail_request->first_batch_issue_time_ps;
        link.end_time_ps = tail_request->completed ? tail_request->completion_time_ps : tail_request->first_batch_issue_time_ps;
        if (resource_convergence_complete) {
            link.evidence =
                "Tail request issued " + std::to_string(tail_request->batch_issue_count) +
                " batch(es); resource convergence matched " +
                std::to_string(resource_convergence_report->converged_request_count) +
                " collective phase(s) to memory and device semantics before fabric realization.";
        } else {
            link.evidence =
                "Tail request issued " + std::to_string(tail_request->batch_issue_count) +
                " batch(es), but request-level S4/S6 attribution is still partial.";
        }
        report.cause_chain.push_back(link);
    }

    if (has_resource_convergence) {
        TailContributingFactor factor;
        factor.subsystem = SubsystemId::S4;
        factor.factor_code = resource_convergence_complete
            ? "resource_device_match_coverage"
            : "resource_device_match_gap";
        factor.detail = resource_convergence_complete
            ? "All fabric-bound collective phases had matched device timing evidence."
            : "Some fabric-bound collective phases are missing device timing evidence.";
        factor.score = static_cast<double>(resource_convergence_report->converged_request_count);
        report.contributing_factors.push_back(factor);
    }

    if (runtime_batching_delay_ps > 0) {
        TailAttributionRankRecord rank;
        rank.subsystem = SubsystemId::S1;
        rank.component_code = "runtime_batching_delay";
        rank.detail = "Admit-to-first-batch delay for the selected tail request.";
        rank.score_ps = static_cast<double>(runtime_batching_delay_ps);
        rank.evidence_link = "S1RuntimeRequestSummary:" + tail_request->request_id;
        ranking_candidates.push_back(rank);
    }
    if (selected_dominant_phase != nullptr) {
        if (selected_dominant_phase->memory_latency_us > 0.0) {
            TailAttributionRankRecord rank;
            rank.subsystem = SubsystemId::S3;
            rank.component_code = "memory_latency";
            rank.detail =
                "Matched memory evidence for dominant Fabric phase " +
                selected_dominant_phase->phase_id +
                " with operation " +
                selected_dominant_phase->memory_operation + ".";
            rank.score_ps = selected_dominant_phase->memory_latency_us * 1e6;
            rank.evidence_link =
                "MetricsReport:phase_memory=" + selected_dominant_phase->phase_id +
                ":memory_event=" + selected_dominant_phase->memory_event_id;
            ranking_candidates.push_back(rank);
        }
        if (selected_dominant_phase->device_latency_us > 0.0) {
            TailAttributionRankRecord rank;
            rank.subsystem = SubsystemId::S4;
            rank.component_code = "device_latency";
            rank.detail =
                "Matched device evidence for dominant Fabric phase " +
                selected_dominant_phase->phase_id +
                " with profile " +
                selected_dominant_phase->device_profile + ".";
            rank.score_ps = selected_dominant_phase->device_latency_us * 1e6;
            rank.evidence_link =
                "MetricsReport:phase_device=" + selected_dominant_phase->phase_id +
                ":device_task=" + selected_dominant_phase->device_task_id;
            ranking_candidates.push_back(rank);
        }
        if (selected_dominant_phase->queue_delay_us > 0.0) {
            TailAttributionRankRecord rank;
            rank.subsystem = SubsystemId::S6;
            rank.component_code = "fabric_queue_delay";
            rank.detail =
                "Fabric queue delay on dominant phase " +
                selected_dominant_phase->phase_id + ".";
            rank.score_ps = selected_dominant_phase->queue_delay_us * 1e6;
            rank.evidence_link =
                "MetricsReport:request_fabric_phase=" + selected_dominant_phase->request_id +
                ":phase=" + selected_dominant_phase->phase_id;
            ranking_candidates.push_back(rank);
        }
        if (selected_dominant_phase->congestion_delay_us > 0.0) {
            TailAttributionRankRecord rank;
            rank.subsystem = SubsystemId::S6;
            rank.component_code = "fabric_congestion_delay";
            rank.detail =
                "Fabric congestion delay on dominant phase " +
                selected_dominant_phase->phase_id + ".";
            rank.score_ps = selected_dominant_phase->congestion_delay_us * 1e6;
            rank.evidence_link =
                "MetricsReport:request_fabric_phase=" + selected_dominant_phase->request_id +
                ":phase=" + selected_dominant_phase->phase_id;
            ranking_candidates.push_back(rank);
        }
    } else if (selected_request_fabric != nullptr) {
        if (selected_request_fabric->queue_delay_us > 0.0) {
            TailAttributionRankRecord rank;
            rank.subsystem = SubsystemId::S6;
            rank.component_code = "fabric_queue_delay";
            rank.detail = "Request-level Fabric queue delay for the selected tail request.";
            rank.score_ps = selected_request_fabric->queue_delay_us * 1e6;
            rank.evidence_link = "MetricsReport:request_fabric=" + selected_request_fabric->request_id;
            ranking_candidates.push_back(rank);
        }
        if (selected_request_fabric->congestion_delay_us > 0.0) {
            TailAttributionRankRecord rank;
            rank.subsystem = SubsystemId::S6;
            rank.component_code = "fabric_congestion_delay";
            rank.detail = "Request-level Fabric congestion delay for the selected tail request.";
            rank.score_ps = selected_request_fabric->congestion_delay_us * 1e6;
            rank.evidence_link = "MetricsReport:request_fabric=" + selected_request_fabric->request_id;
            ranking_candidates.push_back(rank);
        }
    }
    if (ranking_candidates.empty() && !has_fabric_records && tail_request->completed &&
        tail_request->batch_issue_count > 0 &&
        tail_request->completion_time_ps > tail_request->first_batch_issue_time_ps) {
        TailCauseChainLink interval;
        interval.subsystem = SubsystemId::S1;
        interval.cause_code = "runtime_post_batch_elapsed";
        interval.title = "Batch issue to request completion";
        interval.start_time_ps = tail_request->first_batch_issue_time_ps;
        interval.end_time_ps = tail_request->completion_time_ps;
        interval.evidence = "Elapsed runtime after the first batch issue; the interval is not "
                            "decomposed into device, KV cache, or scheduling time.";

        TailAttributionRankRecord rank;
        rank.subsystem = interval.subsystem;
        rank.component_code = interval.cause_code;
        rank.detail = interval.evidence;
        rank.score_ps = static_cast<double>(interval.end_time_ps - interval.start_time_ps);
        rank.evidence_link = "S1RuntimeRequestSummary:" + tail_request->request_id;
        ranking_candidates.push_back(std::move(rank));
        report.cause_chain.push_back(std::move(interval));
    }
    std::stable_sort(report.cause_chain.begin(), report.cause_chain.end(),
                     [](const TailCauseChainLink& lhs, const TailCauseChainLink& rhs) {
                         return lhs.start_time_ps < rhs.start_time_ps ||
                                (lhs.start_time_ps == rhs.start_time_ps &&
                                 lhs.end_time_ps < rhs.end_time_ps);
                     });
    finalize_attribution_ranking(report, ranking_candidates);
    append_missing_generated_attribution_nodes(report);
    for (const auto& record : report.attribution_ranking) {
        if (record.evidence_link.find("MetricsReport:") == 0 &&
            std::find(report.metric_evidence_links.begin(), report.metric_evidence_links.end(),
                      record.evidence_link) == report.metric_evidence_links.end()) {
            report.metric_evidence_links.push_back(record.evidence_link);
        }
    }

    report.confidence = 0.35;
    report.completeness = 0.30;
    if (!report.cause_chain.empty()) {
        report.confidence += 0.15;
        report.completeness += 0.20;
    }
    if (tail_request->completed || tail_request->rejected) {
        report.confidence += 0.10;
        report.completeness += 0.10;
    }
    if (tail_request->kv_grow_count > 0 || tail_request->reject_reason == "kv_capacity_exceeded") {
        report.confidence += 0.10;
    }
    if (tail_request->batch_issue_count > 0) {
        report.completeness += 0.05;
    }
    if (metrics_report != nullptr) {
        report.confidence += 0.05;
        report.completeness += 0.05;
    }
    if (resource_convergence_complete) {
        report.confidence += 0.10;
        report.completeness += 0.15;
    } else if (has_resource_convergence) {
        report.completeness += 0.05;
    }

    if (!resource_convergence_complete) {
        report.unresolved_gaps.push_back("S4 device timing is not yet fused into the request-level cause chain.");
        report.unresolved_gaps.push_back("S6 evidence is derived from batch issuance, not a closed S7-hosted execution envelope.");
    } else {
        report.validation_links.push_back("ResourceConvergenceReport:complete");
    }
    if (has_resource_convergence && !resource_convergence_complete) {
        for (const auto& issue : resource_convergence_report->issues) {
            report.unresolved_gaps.push_back(issue.issue_id + ":" + issue.phase_id + ":" + issue.detail);
        }
    }
    report.unresolved_gaps.push_back("TailCauseChainReport currently covers S1/S3-first signals and should be treated as partial attribution.");
    report.validation_links.push_back("S1RuntimeRequestSummary:" + tail_request->request_id);
    return report;
}

MetricsReport build_metrics_report(
    const S1RuntimeEventTrace& trace,
    const S1RuntimeEventSummary& summary,
    const std::map<std::string, S1RuntimeRequestSummary>& request_summaries,
    const TraceProvenance& provenance,
    const std::string& metric_scope,
    bool has_fabric_timeline,
    const ResourceConvergenceReport* resource_convergence_report,
    const SystemMetricsInput* system_metrics_input,
    const std::vector<ResourceOperationRecord>* resource_operations) {
    MetricsReport report;
    report.trace_name = trace.trace_name;
    report.report_id = trace.trace_name.empty() ? "metrics-report" : trace.trace_name + "-metrics";
    report.metric_scope = metric_scope.empty() ? "runtime_event_boundary" : metric_scope;
    report.metric_lane = resolve_metric_lane(provenance);
    report.evidence_tier =
        resolve_metric_evidence_tier(provenance, has_fabric_timeline, resource_convergence_report);
    report.trace_provenance = provenance;
    if (system_metrics_input != nullptr) {
        report.system_metrics = *system_metrics_input;
    } else {
        report.system_metrics.has_fabric_timeline = has_fabric_timeline;
    }
    refresh_pd_disaggregation_metrics(report.system_metrics);
    attach_runtime_pd_disaggregation_metrics(report.system_metrics.pd_disaggregation, request_summaries);
    report.observation_start_time_ps = summary.first_event_time_ps;
    report.observation_end_time_ps = summary.last_event_time_ps;
    report.request_count = static_cast<uint64_t>(request_summaries.size());
    if (resource_convergence_report != nullptr) {
        report.has_resource_convergence_evidence = true;
        report.resource_collective_phase_count =
            static_cast<uint64_t>(resource_convergence_report->collective_phase_count);
        report.resource_converged_request_count =
            static_cast<uint64_t>(resource_convergence_report->converged_request_count);
        report.missing_memory_event_count =
            static_cast<uint64_t>(resource_convergence_report->missing_memory_event_count);
        report.missing_device_task_count =
            static_cast<uint64_t>(resource_convergence_report->missing_device_task_count);
        if (resource_convergence_report->complete()) {
            report.resource_convergence_summary =
                "Resource semantics are fully matched for fabric-bound collective phases.";
        } else {
            report.resource_convergence_summary =
                "Resource semantics are partially matched; inspect missing memory or device evidence before making cross-layer claims.";
        }
    } else {
        report.resource_convergence_summary =
            "No resource convergence evidence was attached to this metrics report.";
    }

    if (!summary.has_events) {
        report.claim_scope_summary =
            "No runtime event evidence is available, so request-level TTFT, TPOT, and throughput are not meaningful for this boundary.";
        report.boundary_notes.push_back("No runtime events were available; request-level metrics are not meaningful for this boundary.");
        return report;
    }

    std::vector<uint64_t> completed_ttft_values;
    std::vector<uint64_t> completed_tpot_values;
    std::vector<uint64_t> completed_latency_values;
    // Index by actual owners once. Keep each owner's original insertion
    // order, including shared operations, for stable profile attribution.
    using Interval = std::pair<uint64_t, uint64_t>;
    struct RequestEvidence {
        std::vector<Interval> network, collective, noncollective;
        std::vector<const ResourceOperationRecord *> operations;
        std::vector<const FabricPhaseContributionRecord *> phases;
        const FabricRequestContributionRecord *fabric = nullptr;
    };
    std::map<std::string, RequestEvidence> evidence_by_request;
    for (const auto &interval : report.system_metrics.request_network_wait_intervals) {
        if (interval.start_time_ps >= interval.end_time_ps)
            continue;
        auto &evidence = evidence_by_request[interval.request_id];
        evidence.network.emplace_back(interval.start_time_ps, interval.end_time_ps);
        auto &part = interval.collective ? evidence.collective : evidence.noncollective;
        part.emplace_back(interval.start_time_ps, interval.end_time_ps);
    }
    for (const auto &phase : report.system_metrics.phase_fabric_contributions)
        evidence_by_request[phase.request_id].phases.push_back(&phase);
    for (const auto &fabric : report.system_metrics.request_fabric_contributions) {
        auto &first = evidence_by_request[fabric.request_id].fabric;
        if (!first)
            first = &fabric;
    }
    const auto operation_request_ids = [](const ResourceOperationRecord &operation) {
        std::vector<std::string> ids;
        const auto append = [&](const std::string &value) {
            if (!value.empty() &&
                std::find(ids.begin(), ids.end(), value) == ids.end())
                ids.push_back(value);
        };
        const auto append_normalized_owner = [&](const std::string &value) {
            append(value);
            // S7 resource semantics historically used a trace-scoped
            // owner (`<trace>::request::<runtime-id>`) internally.
            // Accept that representation at the metrics boundary so
            // older evidence remains attributable while new hosted
            // records expose the plain runtime request ID.
            const std::string marker = "::request::";
            const size_t marker_position = value.rfind(marker);
            if (marker_position != std::string::npos &&
                marker_position + marker.size() < value.size()) {
                append(value.substr(marker_position + marker.size()));
            }
        };
        const auto owner = operation.attributes.find("resource_owner_request_id");
        const auto request_id = operation.attributes.find("request_id");
        const auto data_request = operation.attributes.find("data_request_id");
        if (owner != operation.attributes.end())
            append_normalized_owner(owner->second);
        if (request_id != operation.attributes.end())
            append_normalized_owner(request_id->second);
        if (data_request != operation.attributes.end())
            append_normalized_owner(data_request->second);
        const auto batch = operation.attributes.find("request_ids");
        const auto attribution = operation.attributes.find("request_attribution");
        if (batch != operation.attributes.end() &&
            attribution != operation.attributes.end() && attribution->second == "shared") {
            size_t begin = 0;
            while (begin <= batch->second.size()) {
                const size_t end = batch->second.find(',', begin);
                append_normalized_owner(batch->second.substr(
                    begin, end == std::string::npos ? std::string::npos : end - begin));
                if (end == std::string::npos)
                    break;
                begin = end + 1;
            }
        }
        return ids;
    };
    if (resource_operations) {
        for (const auto &operation : *resource_operations)
            for (const auto &id : operation_request_ids(operation))
                evidence_by_request[id].operations.push_back(&operation);
    }
    const auto assign_device_profile_lineage = [](RequestMetricsRecord& record,
                                                  const FabricPhaseContributionRecord& phase) {
        if (phase.device_profile.empty() && phase.device_profile_selection.empty() &&
            phase.device_profile_asset_id.empty() && phase.device_profile_claim_scope.empty())
            return;
        if (record.device_profile.empty() && record.device_profile_selection.empty() &&
            record.device_profile_asset_id.empty() && record.device_profile_claim_scope.empty()) {
            record.device_profile = phase.device_profile;
            record.device_profile_selection = phase.device_profile_selection;
            record.device_profile_asset_id = phase.device_profile_asset_id;
            record.device_profile_claim_scope = phase.device_profile_claim_scope;
            return;
        }
        if (record.device_profile == "mixed" || record.device_profile != phase.device_profile ||
            record.device_profile_selection != phase.device_profile_selection ||
            record.device_profile_asset_id != phase.device_profile_asset_id ||
            record.device_profile_claim_scope != phase.device_profile_claim_scope) {
            record.device_profile = "mixed";
            record.device_profile_selection = "mixed";
            record.device_profile_asset_id = "mixed";
            record.device_profile_claim_scope = "mixed";
        }
    };

    for (const auto& [_, request] : request_summaries) {
        RequestMetricsRecord record;
        record.request_id = request.request_id;
        record.arrival_time_ps = request.arrival_time_ps;
        record.first_token_time_ps = request.first_token_time_ps;
        record.completion_time_ps = request.completion_time_ps;
        record.decode_step_count = request.decode_step_count;
        record.batch_issue_count = request.batch_issue_count;
        record.has_first_token_time = request.has_first_token_time;
        double network_wait_us = 0.0;
        double network_backpressure_us = 0.0;
        double kv_wait_us = 0.0;
        double device_wait_us = 0.0;
        double collective_wait_us = 0.0;
        std::set<std::string> counted_memory_operations;
        std::set<std::string> counted_device_operations;
        std::map<std::string, std::vector<std::pair<uint64_t, uint64_t>>> kv_intervals;
        std::set<std::string> kv_source_identities, kv_destination_identities;
        bool rank_local_kv = false;
        auto &evidence = evidence_by_request[request.request_id];
        for (const auto *phase_ptr : evidence.phases) {
            const auto &phase = *phase_ptr;
            const std::string memory_operation_id =
                phase.memory_event_id.empty()
                    ? phase.memory_operation
                    : phase.memory_event_id;
            if (memory_operation_id.empty() ||
                counted_memory_operations.insert(memory_operation_id).second) {
                kv_wait_us += phase.memory_latency_us;
            }
            const std::string device_operation_id =
                phase.device_task_id.empty()
                    ? phase.device_stream_id
                    : phase.device_task_id;
            // A phase may carry device lineage without carrying any device-wait timing
            // (for example, dense DES annotation only records the matched operation).
            // Keep that operation eligible for the resource-operation fallback, which
            // has the authoritative execution interval. Only positive phase timing
            // proves that the operation has already been accounted for here.
            if (device_operation_id.empty() ||
                (phase.device_contention_delay_us > 0.0 &&
                 counted_device_operations.insert(device_operation_id).second)) {
                device_wait_us += phase.device_contention_delay_us;
            }
            assign_device_profile_lineage(record, phase);
        }
        if (resource_operations != nullptr) {
            const auto operation_latency_us = [](const ResourceOperationRecord &operation) {
                if (operation.completion_time_ps < operation.start_time_ps)
                    return 0.0;
                return static_cast<double>(operation.completion_time_ps -
                                            operation.start_time_ps) /
                       1'000'000.0;
            };
            std::vector<std::pair<uint64_t, uint64_t>> uncovered_device_intervals;
            for (const auto *op : evidence.operations) {
                const auto &operation = *op;
                if (operation.contract.resource_kind == "kv_cache") {
                    const auto evicted = operation.attributes.find("kv_evicted_bytes");
                    if (evicted != operation.attributes.end()) {
                        const uint64_t bytes = std::stoull(evicted->second);
                        record.kv_eviction_bytes = bytes > std::numeric_limits<uint64_t>::max() -
                            record.kv_eviction_bytes ? std::numeric_limits<uint64_t>::max()
                                                     : record.kv_eviction_bytes + bytes;
                    }
                }
                if (operation.state != "completed") continue;
                if (operation.contract.resource_kind == "kv_cache") {
                    if (counted_memory_operations.insert(operation.contract.operation_id).second)
                        kv_wait_us += operation_latency_us(operation);
                    const auto source = operation.attributes.find("source_rank_id");
                    const auto destination = operation.attributes.find("destination_rank_id");
                    if (source != operation.attributes.end()) {
                        rank_local_kv = true;
                        const auto device = operation.attributes.find("source_device_id");
                        if (!source->second.empty() && device != operation.attributes.end())
                            kv_source_identities.insert(source->second + "@" + device->second);
                    }
                    if (destination != operation.attributes.end()) {
                        const auto device = operation.attributes.find("destination_device_id");
                        if (!destination->second.empty() && device != operation.attributes.end())
                            kv_destination_identities.insert(destination->second + "@" + device->second);
                    }
                    std::string reason;
                    const auto charge = [](uint64_t &total, uint64_t bytes) {
                        total = bytes > std::numeric_limits<uint64_t>::max() - total
                                    ? std::numeric_limits<uint64_t>::max() : total + bytes;
                    };
                    if (operation.operation_kind == "remote_read") {
                        reason = "remote_read";
                        charge(record.kv_bytes_read, operation.contract.bytes);
                    } else if (operation.operation_kind == "migrate") {
                        const auto purpose = operation.attributes.find("transfer_purpose");
                        reason = purpose != operation.attributes.end() &&
                                         purpose->second == "pd_handoff" ? "pd_handoff" : "migration";
                        charge(record.kv_bytes_migrated, operation.contract.bytes);
                    } else if (operation.operation_kind == "allocate" ||
                               operation.operation_kind == "grow") reason = "allocation";
                    if (!reason.empty() && operation.completion_time_ps >= operation.start_time_ps) {
                        kv_intervals[reason].emplace_back(operation.start_time_ps,
                                                          operation.completion_time_ps);
                        kv_intervals["all"].emplace_back(operation.start_time_ps,
                                                       operation.completion_time_ps);
                    }
                } else if (operation.contract.resource_kind == "device" &&
                           counted_device_operations.insert(operation.contract.operation_id)
                               .second) {
                    if (operation.completion_time_ps > operation.start_time_ps)
                        uncovered_device_intervals.emplace_back(operation.start_time_ps,
                                                               operation.completion_time_ps);
                    FabricPhaseContributionRecord profile_phase;
                    const auto profile = operation.attributes.find("profile_id");
                    const auto selection = operation.attributes.find("profile_selection");
                    const auto asset = operation.attributes.find("calibration_asset_id");
                    const auto claim = operation.attributes.find("profile_claim_scope");
                    profile_phase.device_profile =
                        profile == operation.attributes.end() ? "" : profile->second;
                    profile_phase.device_profile_selection =
                        selection == operation.attributes.end() ? "" : selection->second;
                    profile_phase.device_profile_asset_id =
                        asset == operation.attributes.end() ? "" : asset->second;
                    profile_phase.device_profile_claim_scope =
                        claim == operation.attributes.end() ? "" : claim->second;
                    assign_device_profile_lineage(record, profile_phase);
                }
            }
            std::sort(uncovered_device_intervals.begin(), uncovered_device_intervals.end());
            if (!uncovered_device_intervals.empty()) {
                uint64_t interval_start = uncovered_device_intervals.front().first;
                uint64_t interval_end = uncovered_device_intervals.front().second;
                long double union_ps = 0.0L;
                for (size_t index = 1; index < uncovered_device_intervals.size(); ++index) {
                    const auto [start, end] = uncovered_device_intervals[index];
                    if (start <= interval_end) {
                        interval_end = std::max(interval_end, end);
                        continue;
                    }
                    union_ps += static_cast<long double>(interval_end) - interval_start;
                    interval_start = start;
                    interval_end = end;
                }
                union_ps += static_cast<long double>(interval_end) - interval_start;
                device_wait_us += static_cast<double>(union_ps / 1'000'000.0L);
            }
        }
        const auto to_ps = [](const double microseconds) -> uint64_t {
            if (!(microseconds > 0.0) || !std::isfinite(microseconds))
                return 0;
            const long double ps = static_cast<long double>(microseconds) * 1000000.0L;
            return ps >= static_cast<long double>(std::numeric_limits<uint64_t>::max())
                       ? std::numeric_limits<uint64_t>::max()
                       : static_cast<uint64_t>(std::llround(ps));
        };
        record.network_wait_ps = to_ps(network_wait_us);
        record.network_backpressure_ps = to_ps(network_backpressure_us);
        record.kv_wait_ps = to_ps(kv_wait_us);
        const auto interval_union = [](std::vector<std::pair<uint64_t, uint64_t>> intervals) {
            std::sort(intervals.begin(), intervals.end());
            uint64_t total = 0, end = 0;
            for (const auto &[start, finish] : intervals) {
                if (finish < start) continue;
                if (finish > std::max(start, end))
                    total += finish - std::max(start, end);
                end = std::max(end, finish);
            }
            return total;
        };
        record.kv_allocation_wait_ps = interval_union(kv_intervals["allocation"]);
        record.kv_remote_read_wait_ps = interval_union(kv_intervals["remote_read"]);
        record.kv_migration_wait_ps = interval_union(kv_intervals["migration"]);
        record.kv_pd_handoff_wait_ps = interval_union(kv_intervals["pd_handoff"]);
        std::vector<std::pair<uint64_t, uint64_t>> pressure_intervals;
        std::optional<uint64_t> pressure_start;
        for (const auto &event : trace.events) {
            if (event.request_id != record.request_id) continue;
            if (event.kind == RuntimeEventKind::MemoryBackpressure) {
                const bool relief = event.detail.find("kv_pool_pressure_relief") != std::string::npos ||
                                    event.detail.find("s3_kv_pressure_relief") != std::string::npos;
                if (relief && pressure_start) {
                    if (event.event_time_ps >= *pressure_start)
                        pressure_intervals.emplace_back(*pressure_start, event.event_time_ps);
                    pressure_start.reset();
                } else if (!relief && !pressure_start) pressure_start = event.event_time_ps;
            } else if (pressure_start &&
                       (event.kind == RuntimeEventKind::Admit ||
                        event.kind == RuntimeEventKind::BatchIssue ||
                        event.kind == RuntimeEventKind::Complete ||
                        event.kind == RuntimeEventKind::Reject)) {
                if (event.event_time_ps >= *pressure_start)
                    pressure_intervals.emplace_back(*pressure_start, event.event_time_ps);
                pressure_start.reset();
            }
        }
        record.kv_pressure_wait_ps = interval_union(pressure_intervals);
        if (rank_local_kv) {
            kv_intervals["all"].insert(kv_intervals["all"].end(), pressure_intervals.begin(),
                                       pressure_intervals.end());
            record.kv_wait_ps = interval_union(kv_intervals["all"]);
            kv_wait_us = static_cast<double>(record.kv_wait_ps) / 1'000'000.0;
        }
        const auto join = [](const std::set<std::string> &items) {
            std::string result;
            for (const auto &item : items) {
                if (!result.empty()) result += ',';
                result += item;
            }
            return result;
        };
        record.kv_source_identity = join(kv_source_identities);
        record.kv_destination_identity = join(kv_destination_identities);
        const std::array<std::pair<const char *, uint64_t>, 5> kv_waits = {{
            {"allocation", record.kv_allocation_wait_ps},
            {"pressure", record.kv_pressure_wait_ps},
            {"remote_read", record.kv_remote_read_wait_ps},
            {"migration", record.kv_migration_wait_ps},
            {"pd_handoff", record.kv_pd_handoff_wait_ps}}};
        const auto dominant_kv = std::max_element(
            kv_waits.begin(), kv_waits.end(), [](const auto &a, const auto &b) {
                return a.second < b.second;
            });
        record.dominant_kv_wait_reason = dominant_kv->second ? dominant_kv->first : "none";
        record.device_wait_ps = to_ps(device_wait_us);
        record.collective_wait_ps = to_ps(collective_wait_us);
        if (!evidence.network.empty()) {
            record.network_wait_ps = interval_union(std::move(evidence.network));
            record.collective_wait_ps = interval_union(std::move(evidence.collective));
            record.noncollective_network_wait_ps = interval_union(std::move(evidence.noncollective));
            record.network_wait_overlap_ps = record.noncollective_network_wait_ps -
                                             (record.network_wait_ps - record.collective_wait_ps);
            // Historical field is an alias, never a second contribution.
            record.network_backpressure_ps = record.network_wait_ps;
            network_wait_us = static_cast<double>(record.network_wait_ps) / 1000000.0;
            collective_wait_us = static_cast<double>(record.collective_wait_ps) / 1000000.0;
        }
        const std::array<std::pair<const char *, double>, 4> waits = {{
            {"network", network_wait_us},
            {"kv", kv_wait_us}, {"device", device_wait_us}, {"collective", collective_wait_us}}};
        const auto dominant = std::max_element(
            waits.begin(), waits.end(), [](const auto &lhs, const auto &rhs) {
                if (lhs.second != rhs.second)
                    return lhs.second < rhs.second;
                return std::string(lhs.first) > std::string(rhs.first);
            });
        record.dominant_wait_reason = dominant == waits.end() || dominant->second <= 0.0
                                          ? "none"
                                          : dominant->first;
        if (evidence.fabric) {
            record.network_profile = evidence.fabric->network_profile;
            record.network_profile_selection = evidence.fabric->network_profile_selection;
            record.network_profile_asset_id = evidence.fabric->network_profile_asset_id;
            record.network_profile_claim_scope = evidence.fabric->network_profile_claim_scope;
        }

        if (request.completed) {
            record.status = "completed";
            report.completed_request_count += 1;
            if (request.completion_time_ps >= request.arrival_time_ps) {
                record.end_to_end_latency_ps = request.completion_time_ps - request.arrival_time_ps;
                record.has_end_to_end_latency_sample = true;
                completed_latency_values.push_back(record.end_to_end_latency_ps);
            }
            if (request.has_first_token_time &&
                request.first_token_time_ps >= request.arrival_time_ps) {
                record.ttft_ps = request.first_token_time_ps - request.arrival_time_ps;
                record.has_ttft_sample = true;
                completed_ttft_values.push_back(record.ttft_ps);
            }
            if (request.has_first_token_time && request.decode_step_count >= 2 &&
                request.completion_time_ps >= request.first_token_time_ps) {
                record.tpot_ps = (request.completion_time_ps - request.first_token_time_ps) /
                                 (request.decode_step_count - 1);
                record.has_tpot_sample = true;
                completed_tpot_values.push_back(record.tpot_ps);
            }
        } else if (request.rejected) {
            record.status = "rejected";
            report.rejected_request_count += 1;
        } else {
            record.status = "incomplete";
            report.boundary_notes.push_back(
                "Request " + request.request_id + " has no completion or rejection event.");
        }

        report.request_metrics.push_back(record);
    }

    report.ttft_distribution = summarize_distribution(completed_ttft_values);
    report.tpot_distribution = summarize_distribution(completed_tpot_values);
    report.end_to_end_latency_distribution = summarize_distribution(completed_latency_values);

    const uint64_t observation_window_ps =
        summary.last_event_time_ps >= summary.first_event_time_ps
            ? summary.last_event_time_ps - summary.first_event_time_ps
            : 0;
    if (observation_window_ps > 0) {
        report.throughput_requests_per_second =
            static_cast<double>(report.completed_request_count) * 1e12 /
            static_cast<double>(observation_window_ps);
    } else {
        report.boundary_notes.push_back("Observation window is zero; throughput is reported as 0.");
    }

    if (report.completed_request_count == 0) {
        report.boundary_notes.push_back("No completed requests were available for TTFT, TPOT, or throughput metrics.");
    }
    if (report.metric_lane == "held_out_real_trace") {
        report.claim_scope_summary =
            "Request-level TTFT, TPOT, and throughput are derived from held-out real-trace runtime evidence within " +
            report.metric_scope + ".";
    } else if (report.metric_lane == "synthetic_consistency") {
        report.claim_scope_summary =
            "Request-level TTFT, TPOT, and throughput are derived from synthetic runtime evidence within " +
            report.metric_scope + "; use these metrics for consistency checks, not final fidelity claims.";
    } else {
        report.claim_scope_summary =
            "Request-level TTFT, TPOT, and throughput are derived from runtime event evidence within " +
            report.metric_scope + ".";
    }
    if (has_fabric_timeline) {
        if (resource_convergence_report != nullptr && resource_convergence_report->complete()) {
            report.boundary_notes.push_back(
                "Fabric realization evidence is present and every fabric-bound collective phase matched memory and device semantics.");
        } else {
            report.boundary_notes.push_back(
                "Fabric realization evidence is present, but request-level metrics are still derived from runtime events.");
        }
    } else {
        report.boundary_notes.push_back(
            "No fabric timeline was available for cross-layer metric reconciliation.");
    }
    if (resource_convergence_report != nullptr && !resource_convergence_report->complete()) {
        report.boundary_notes.push_back(
            "Resource convergence is partial: missing_memory_events=" +
            std::to_string(resource_convergence_report->missing_memory_event_count) +
            ", missing_device_tasks=" +
            std::to_string(resource_convergence_report->missing_device_task_count) + ".");
    }
    if (provenance.source_mode == TraceSourceMode::SyntheticTrace) {
        report.boundary_notes.push_back(
            "Synthetic provenance makes these metrics suitable for consistency and exploratory comparisons, not held-out fidelity claims.");
    } else if (provenance.source_mode == TraceSourceMode::CompatibilityHarnessTrace) {
        report.boundary_notes.push_back(
            "Compatibility-harness provenance makes these metrics semantic cross-check evidence, not hardware-equivalence evidence.");
    } else if (provenance.source_mode == TraceSourceMode::RealTrace &&
               provenance.allowed_claim_scope != AllowedClaimScope::HeldOutValidation) {
        report.boundary_notes.push_back(
            "Real-trace provenance is present, but the claim scope is not held-out validation.");
    }
    return report;
}

void populate_metric_percentile_subjects(MetricsReport& report) {
    report.percentile_subjects.clear();
    const struct {
        const char* kind;
        const MetricDistributionSummary* summary;
        uint64_t RequestMetricsRecord::*value;
        bool RequestMetricsRecord::*has_sample;
    } metric_specs[] = {
        {"ttft_ps", &report.ttft_distribution, &RequestMetricsRecord::ttft_ps,
         &RequestMetricsRecord::has_ttft_sample},
        {"tpot_ps", &report.tpot_distribution, &RequestMetricsRecord::tpot_ps,
         &RequestMetricsRecord::has_tpot_sample},
        {"end_to_end_latency_ps", &report.end_to_end_latency_distribution,
         &RequestMetricsRecord::end_to_end_latency_ps,
         &RequestMetricsRecord::has_end_to_end_latency_sample},
    };
    const auto percentile_value = [](const MetricDistributionSummary& summary,
                                     const uint64_t percentile) {
        if (percentile == 50) {
            return summary.p50_ps;
        }
        if (percentile == 95) {
            return summary.p95_ps;
        }
        return summary.p99_ps;
    };
    for (const auto& spec : metric_specs) {
        for (const uint64_t percentile : {50ULL, 95ULL, 99ULL}) {
            MetricPercentileSubjectSelection selection;
            selection.metric_kind = spec.kind;
            selection.percentile = percentile;
            selection.value_ps = percentile_value(*spec.summary, percentile);
            selection.selection_rule =
                "nearest_rank_order_statistic; exact-value ties return the complete stable request-id set";
            for (const auto& record : report.request_metrics) {
                if (record.status == "completed" && record.*(spec.has_sample) &&
                    record.*(spec.value) == selection.value_ps && spec.summary->sample_count > 0) {
                    selection.member_request_ids.push_back(record.request_id);
                }
            }
            std::sort(selection.member_request_ids.begin(), selection.member_request_ids.end());
            selection.member_request_ids.erase(
                std::unique(selection.member_request_ids.begin(),
                            selection.member_request_ids.end()),
                selection.member_request_ids.end());
            if (spec.summary->sample_count == 0 || selection.member_request_ids.empty()) {
                selection.selection_semantics = "not_applicable";
            } else if (selection.member_request_ids.size() == 1) {
                selection.selection_semantics = "single_request";
                selection.selected_request_id = selection.member_request_ids.front();
            } else {
                selection.selection_semantics = "tie_no_single_request";
            }
            for (const auto& request_id : selection.member_request_ids) {
                StructuredSubjectRef subject;
                subject.kind = "request";
                subject.id = request_id;
                subject.request_id = request_id;
                selection.subject_refs.push_back(std::move(subject));
            }
            report.percentile_subjects.push_back(std::move(selection));
        }
    }
}


MetricsReport build_resource_boundary_metrics_report(
    const S3MemoryTrace& trace,
    const TraceProvenance& provenance,
    const std::string& metric_scope) {
    MetricsReport report;
    report.trace_name = trace.trace_name;
    report.report_id = trace.trace_name.empty() ? "s3-resource-boundary-metrics" : trace.trace_name + "-resource-metrics";
    report.metric_scope = metric_scope.empty() ? "S3->S6" : metric_scope;
    report.metric_lane = resolve_metric_lane(provenance);
    report.evidence_tier = resolve_resource_boundary_evidence_tier(provenance);
    report.trace_provenance = provenance;
    report.claim_scope_summary =
        "Boundary-appropriate resource evidence for an S3 memory/KV trace; request-level TTFT, TPOT, throughput, and Fabric utilization are intentionally absent.";
    report.has_resource_boundary_evidence = true;
    report.resource_boundary_evidence.source_subsystem = "S3";
    report.resource_boundary_evidence.trace_kind = "s3_memory";
    report.resource_boundary_evidence.evidence_count = static_cast<uint64_t>(trace.events.size());
    for (const auto& event : trace.events) {
        report.resource_boundary_evidence.total_bytes += event.memory_bytes;
        report.resource_boundary_evidence.peak_bytes = std::max(report.resource_boundary_evidence.peak_bytes, event.memory_bytes);
        report.resource_boundary_evidence.total_estimated_latency_us += event.estimated_latency_us;
        if (event.estimated_latency_us >= report.resource_boundary_evidence.max_estimated_latency_us) {
            report.resource_boundary_evidence.max_estimated_latency_us = event.estimated_latency_us;
            report.resource_boundary_evidence.dominant_evidence_id = event.event_id;
            report.resource_boundary_evidence.dominant_operation = event.operation;
        }
    }
    report.resource_convergence_summary =
        "Standalone memory/KV boundary evidence was captured without collective semantics; Fabric realization remains not covered for this boundary.";
    report.boundary_notes.push_back(
        "Resource boundary metrics summarize memory/KV evidence only and do not imply Fabric execution.");
    report.boundary_notes.push_back(
        "No runtime events were available; request-level TTFT, TPOT, and throughput are not meaningful for this boundary.");
    report.boundary_notes.push_back(
        "No fabric timeline was available for cross-layer metric reconciliation.");
    return report;
}

MetricsReport build_resource_boundary_metrics_report(
    const S4DeviceTrace& trace,
    const TraceProvenance& provenance,
    const std::string& metric_scope) {
    MetricsReport report;
    report.trace_name = trace.trace_name;
    report.report_id = trace.trace_name.empty() ? "s4-resource-boundary-metrics" : trace.trace_name + "-resource-metrics";
    report.metric_scope = metric_scope.empty() ? "S4->S6" : metric_scope;
    report.metric_lane = resolve_metric_lane(provenance);
    report.evidence_tier = resolve_resource_boundary_evidence_tier(provenance);
    report.trace_provenance = provenance;
    report.claim_scope_summary =
        "Boundary-appropriate resource evidence for an S4 device trace; request-level TTFT, TPOT, throughput, and Fabric utilization are intentionally absent.";
    report.has_resource_boundary_evidence = true;
    report.resource_boundary_evidence.source_subsystem = "S4";
    report.resource_boundary_evidence.trace_kind = "s4_device";
    report.resource_boundary_evidence.evidence_count = static_cast<uint64_t>(trace.tasks.size());
    for (const auto& task : trace.tasks) {
        report.resource_boundary_evidence.total_bytes += task.input_bytes;
        report.resource_boundary_evidence.peak_bytes = std::max(report.resource_boundary_evidence.peak_bytes, task.input_bytes);
        report.resource_boundary_evidence.total_estimated_latency_us += task.estimated_latency_us;
        if (task.estimated_latency_us >= report.resource_boundary_evidence.max_estimated_latency_us) {
            report.resource_boundary_evidence.max_estimated_latency_us = task.estimated_latency_us;
            report.resource_boundary_evidence.dominant_evidence_id = task.task_id;
            report.resource_boundary_evidence.dominant_operation = task.operation_type;
            report.resource_boundary_evidence.dominant_profile = task.device_profile;
        }
    }
    report.resource_convergence_summary =
        "Standalone device boundary evidence was captured without collective semantics; Fabric realization remains not covered for this boundary.";
    report.boundary_notes.push_back(
        "Resource boundary metrics summarize device evidence only and do not imply Fabric execution.");
    report.boundary_notes.push_back(
        "No runtime events were available; request-level TTFT, TPOT, and throughput are not meaningful for this boundary.");
    report.boundary_notes.push_back(
        "No fabric timeline was available for cross-layer metric reconciliation.");
    return report;
}

std::string to_json(const TailCauseChainReport& report) {
    std::ostringstream out;
    out << "{"
        << "\"schema_version\":\"" << escape_json_string(report.schema_version) << "\","
        << "\"run_id\":\"" << escape_json_string(report.run_id) << "\","
        << "\"report_id\":\"" << escape_json_string(report.report_id) << "\","
        << "\"trace_name\":\"" << escape_json_string(report.trace_name) << "\","
        << "\"trace_provenance\":" << to_json(report.trace_provenance) << ","
        << "\"symptom\":\"" << escape_json_string(report.symptom) << "\","
        << "\"explained_entity\":{"
        << "\"kind\":\"" << escape_json_string(report.explained_entity_kind) << "\","
        << "\"id\":\"" << escape_json_string(report.explained_entity_id) << "\""
        << "},"
        << "\"observation_window\":{"
        << "\"start_time_ps\":" << report.observation_start_time_ps << ","
        << "\"end_time_ps\":" << report.observation_end_time_ps
        << "},"
        << "\"cause_chain\":[";
    for (size_t i = 0; i < report.cause_chain.size(); ++i) {
        const auto& link = report.cause_chain[i];
        if (i > 0) {
            out << ",";
        }
        out << "{"
            << "\"cause_id\":\"" << escape_json_string(link.cause_id) << "\","
            << "\"subsystem\":\"" << escape_json_string(to_string(link.subsystem)) << "\","
            << "\"cause_code\":\"" << escape_json_string(link.cause_code) << "\","
            << "\"title\":\"" << escape_json_string(link.title) << "\","
            << "\"evidence\":\"" << escape_json_string(link.evidence) << "\","
            << "\"start_time_ps\":" << link.start_time_ps << ","
            << "\"end_time_ps\":" << link.end_time_ps << ","
            << "\"subject_refs\":" << subject_refs_to_json(link.subject_refs) << ","
            << "\"evidence_refs\":" << evidence_refs_to_json(link.evidence_refs);
        if (!link.network_intervals.empty()) {
            out << ",\"network_intervals\":[";
            for (size_t j = 0; j < link.network_intervals.size(); ++j) {
                const auto &part = link.network_intervals[j];
                if (j) out << ",";
                out << "{\"component_code\":\"" << escape_json_string(part.component_code)
                    << "\",\"demand_id\":\"" << escape_json_string(part.demand_id)
                    << "\",\"link_id\":\"" << escape_json_string(part.link_id)
                    << "\",\"attempt\":" << part.attempt
                    << ",\"start_time_ps\":" << part.start_time_ps
                    << ",\"end_time_ps\":" << part.end_time_ps << ",\"evidence\":\""
                    << escape_json_string(part.evidence) << "\",\"unresolved_reason\":\""
                    << escape_json_string(part.unresolved_reason) << "\"";
                if (!part.evidence_refs.empty())
                    out << ",\"evidence_refs\":" << evidence_refs_to_json(part.evidence_refs);
                out << '}';
            }
            out << "]";
        }
        out << "}";
    }
    out << "],"
        << "\"contributing_factors\":[";
    for (size_t i = 0; i < report.contributing_factors.size(); ++i) {
        const auto& factor = report.contributing_factors[i];
        if (i > 0) {
            out << ",";
        }
        out << "{"
            << "\"subsystem\":\"" << escape_json_string(to_string(factor.subsystem)) << "\","
            << "\"factor_code\":\"" << escape_json_string(factor.factor_code) << "\","
            << "\"detail\":\"" << escape_json_string(factor.detail) << "\","
            << "\"score\":" << format_auditable_number(factor.score)
            << "}";
    }
    out << "],"
        << "\"attribution_ranking\":[";
    for (size_t i = 0; i < report.attribution_ranking.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << attribution_rank_to_json(report.attribution_ranking[i]);
    }
    out << "],"
        << "\"attribution_audit\":{"
        << "\"status\":\"" << escape_json_string(report.attribution_audit_status) << "\","
        << "\"evidence_tier\":\"" << escape_json_string(report.attribution_evidence_tier) << "\","
        << "\"score_total_ps\":" << format_auditable_number(report.attribution_score_total_ps)
        << ","
        << "\"share_sum\":" << format_auditable_number(report.attribution_share_sum) << ","
        << "\"conserved\":" << (report.attribution_conserved ? "true" : "false") << ","
        << "\"propagation_complete\":"
        << (report.attribution_propagation_complete ? "true" : "false") << ","
        << "\"issues\":[";
    for (size_t i = 0; i < report.attribution_audit_issues.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(report.attribution_audit_issues[i]) << "\"";
    }
    out << "]},"
        << "\"confidence\":" << format_ratio_or_null(report.confidence) << ","
        << "\"completeness\":" << format_ratio_or_null(report.completeness) << ","
        << "\"validation_links\":[";
    for (size_t i = 0; i < report.validation_links.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(report.validation_links[i]) << "\"";
    }
    out << "],"
        << "\"metric_evidence_links\":[";
    for (size_t i = 0; i < report.metric_evidence_links.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(report.metric_evidence_links[i]) << "\"";
    }
    out << "],"
        << "\"resource_evidence_links\":[";
    for (size_t i = 0; i < report.resource_evidence_links.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(report.resource_evidence_links[i]) << "\"";
    }
    out << "],"
        << "\"unresolved_gaps\":[";
    for (size_t i = 0; i < report.unresolved_gaps.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(report.unresolved_gaps[i]) << "\"";
    }
    out << "]"
        << "}";
    return out.str();
}

std::string to_json(const MetricsReport& report) {
    std::ostringstream out;
    out << "{"
        << "\"schema_version\":\"" << escape_json_string(report.schema_version) << "\","
        << "\"run_id\":\"" << escape_json_string(report.run_id) << "\","
        << "\"report_id\":\"" << escape_json_string(report.report_id) << "\","
        << "\"trace_name\":\"" << escape_json_string(report.trace_name) << "\","
        << "\"host_path\":\"" << escape_json_string(report.host_path) << "\","
        << "\"metric_scope\":\"" << escape_json_string(report.metric_scope) << "\","
        << "\"metric_lane\":\"" << escape_json_string(report.metric_lane) << "\","
        << "\"evidence_tier\":\"" << escape_json_string(report.evidence_tier) << "\","
        << "\"claim_scope_summary\":\"" << escape_json_string(report.claim_scope_summary) << "\","
        << "\"trace_provenance\":" << to_json(report.trace_provenance) << ","
        << "\"observation_window\":{"
        << "\"start_time_ps\":" << report.observation_start_time_ps << ","
        << "\"end_time_ps\":" << report.observation_end_time_ps
        << "},"
        << "\"summary\":{"
        << "\"request_count\":" << report.request_count << ","
        << "\"completed_request_count\":" << report.completed_request_count << ","
        << "\"rejected_request_count\":" << report.rejected_request_count << ","
        << "\"throughput_requests_per_second\":" << format_ratio(report.throughput_requests_per_second)
        << "},"
        << "\"tail_latency_summary\":{"
        << "\"ttft_ps\":" << metric_distribution_to_json(report.ttft_distribution) << ","
        << "\"tpot_ps\":" << metric_distribution_to_json(report.tpot_distribution) << ","
        << "\"end_to_end_latency_ps\":" << metric_distribution_to_json(report.end_to_end_latency_distribution)
        << "},"
        << "\"system_summary\":{"
        << "\"has_fabric_timeline\":" << (report.system_metrics.has_fabric_timeline ? "true" : "false") << ","
        << "\"fabric_record_count\":" << report.system_metrics.fabric_record_count << ","
        << "\"active_fabric_domain_count\":" << report.system_metrics.active_fabric_domain_count << ","
        << "\"fabric_busy_time_ps\":" << report.system_metrics.fabric_busy_time_ps << ","
        << "\"fabric_observation_window_ps\":" << report.system_metrics.fabric_observation_window_ps << ","
        << "\"fabric_utilization_ratio\":" << format_ratio(report.system_metrics.fabric_utilization_ratio) << ","
        << "\"has_fabric_backpressure_signal\":"
        << (report.system_metrics.has_fabric_backpressure_signal ? "true" : "false") << ","
        << "\"fabric_backpressure_event_count\":" << report.system_metrics.fabric_backpressure_event_count << ","
        << "\"dominant_fabric_backpressure_domain_id\":\""
        << escape_json_string(report.system_metrics.dominant_fabric_backpressure_domain_id) << "\","
        << "\"dominant_fabric_backpressure_kind\":\""
        << escape_json_string(report.system_metrics.dominant_fabric_backpressure_kind) << "\","
        << "\"max_fabric_backpressure_delay_us\":"
        << format_ratio(report.system_metrics.max_fabric_backpressure_delay_us) << ","
        << "\"fabric_domain_utilization\":[";
    for (size_t i = 0; i < report.system_metrics.fabric_domain_utilization.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << fabric_domain_utilization_to_json(report.system_metrics.fabric_domain_utilization[i]);
    }
    out << "],"
        << "\"request_fabric_contributions\":[";
    for (size_t i = 0; i < report.system_metrics.request_fabric_contributions.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << fabric_request_contribution_to_json(report.system_metrics.request_fabric_contributions[i]);
    }
    out << "],"
        << "\"phase_fabric_contributions\":[";
    for (size_t i = 0; i < report.system_metrics.phase_fabric_contributions.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << fabric_phase_contribution_to_json(report.system_metrics.phase_fabric_contributions[i]);
    }
    out << "],"
        << "\"pd_disaggregation\":"
        << pd_disaggregation_summary_to_json(report.system_metrics.pd_disaggregation) << ","
        << "\"representative_device_task_count\":"
        << report.system_metrics.representative_device_task_count << ","
        << "\"unmapped_device_task_count\":"
        << report.system_metrics.unmapped_device_task_count << ","
        << "\"device_metrics\":[";
    for (size_t i = 0; i < report.system_metrics.device_metrics.size(); ++i) {
        if (i > 0)
            out << ",";
        const auto& device = report.system_metrics.device_metrics[i];
        out << "{\"device_id\":\"" << escape_json_string(device.device_id) << "\","
            << "\"device_type\":\"" << escape_json_string(device.device_type) << "\","
            << "\"group_id\":\"" << escape_json_string(device.group_id) << "\","
            << "\"evidence_state\":\"" << escape_json_string(device.evidence_state) << "\","
            << "\"task_count\":" << device.task_count << ","
            << "\"prefill_task_count\":" << device.prefill_task_count << ","
            << "\"decode_task_count\":" << device.decode_task_count << ","
            << "\"modeled_memory_bytes\":" << device.modeled_memory_bytes << ","
            << "\"service_time_ps\":" << device.service_time_ps << ","
            << "\"active_time_ps\":" << device.active_time_ps << ","
            << "\"observation_window_ps\":" << device.observation_window_ps << ","
            << "\"active_time_ratio\":" << format_ratio(device.active_time_ratio) << ","
            << "\"hardware_counter_state\":\"not_collected\"}";
    }
    out << "]},"
        << "\"resource_boundary_evidence\":{"
        << "\"has_evidence\":" << (report.has_resource_boundary_evidence ? "true" : "false") << ","
        << "\"summary\":" << resource_boundary_evidence_to_json(report.resource_boundary_evidence)
        << "},"
        << "\"resource_convergence\":{"
        << "\"has_evidence\":" << (report.has_resource_convergence_evidence ? "true" : "false") << ","
        << "\"collective_phase_count\":" << report.resource_collective_phase_count << ","
        << "\"converged_request_count\":" << report.resource_converged_request_count << ","
        << "\"missing_memory_event_count\":" << report.missing_memory_event_count << ","
        << "\"missing_device_task_count\":" << report.missing_device_task_count << ","
        << "\"summary\":\"" << escape_json_string(report.resource_convergence_summary) << "\""
        << "},"
        << "\"fidelity_control\":{"
        << "\"requested_tier\":\"" << escape_json_string(report.requested_tier) << "\","
        << "\"requested_tier_state\":\"" << escape_json_string(report.requested_tier_state) << "\","
        << "\"unsupported_reason\":\"" << escape_json_string(report.unsupported_reason) << "\","
        << "\"capability_registry_version\":\"" << escape_json_string(report.capability_registry_version) << "\","
        << "\"capability_registry_entry_count\":" << report.capability_registry_entry_count << ","
        << "\"des_required_capability_count\":" << report.des_required_capability_count
        << "},"
        << "\"resolution_control\":{"
        << "\"range_label\":\"" << escape_json_string(report.resolution_range_label) << "\","
        << "\"has_downgrades\":" << (report.resolution_has_downgrades ? "true" : "false") << ","
        << "\"has_fallbacks\":" << (report.resolution_has_fallbacks ? "true" : "false") << ","
        << "\"has_not_covered\":" << (report.resolution_has_not_covered ? "true" : "false") << ","
        << "\"has_expected_absence\":" << (report.resolution_has_expected_absence ? "true" : "false") << ","
        << "\"downgrade_count\":" << report.resolution_downgrade_count << ","
        << "\"fallback_count\":" << report.resolution_fallback_count << ","
        << "\"not_covered_count\":" << report.resolution_not_covered_count << ","
        << "\"expected_absence_count\":" << report.resolution_expected_absence_count << ","
        << "\"dominant_resolution\":\"" << escape_json_string(report.resolution_dominant_resolution) << "\","
        << "\"dominant_subsystem\":\"" << escape_json_string(report.resolution_dominant_subsystem) << "\","
        << "\"dominant_detail\":\"" << escape_json_string(report.resolution_dominant_detail) << "\","
        << "\"claim_scope_summary\":\"" << escape_json_string(report.resolution_claim_scope_summary) << "\""
        << "},"
        << "\"resolution_entries\":[";
    for (size_t i = 0; i < report.resolution_entries.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << fidelity_resolution_record_to_json(report.resolution_entries[i]);
    }
    out << "],"
        << "\"des_contract\":{"
        << "\"des_contract_state\":\"" << escape_json_string(report.des_contract_state) << "\","
        << "\"des_required_subsystem_count\":" << report.des_required_subsystem_count << ","
        << "\"des_satisfied_subsystem_count\":" << report.des_satisfied_subsystem_count << ","
        << "\"des_contract_gaps\":[";
    for (size_t gap_index = 0; gap_index < report.des_contract_gaps.size(); ++gap_index) {
        if (gap_index > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(report.des_contract_gaps[gap_index]) << "\"";
    }
    out << "]},"
        << "\"request_metrics\":[";
    for (size_t i = 0; i < report.request_metrics.size(); ++i) {
        const auto& record = report.request_metrics[i];
        if (i > 0) {
            out << ",";
        }
        out << "{"
            << "\"request_id\":\"" << escape_json_string(record.request_id) << "\","
            << "\"status\":\"" << escape_json_string(record.status) << "\","
            << "\"arrival_time_ps\":" << record.arrival_time_ps << ","
            << "\"first_token_time_ps\":" << record.first_token_time_ps << ","
            << "\"completion_time_ps\":" << record.completion_time_ps << ","
            << "\"ttft_ps\":" << record.ttft_ps << ","
            << "\"tpot_ps\":" << record.tpot_ps << ","
            << "\"end_to_end_latency_ps\":" << record.end_to_end_latency_ps << ","
            << "\"has_first_token_time\":" << (record.has_first_token_time ? "true" : "false")
            << ","
            << "\"has_ttft_sample\":" << (record.has_ttft_sample ? "true" : "false") << ","
            << "\"has_tpot_sample\":" << (record.has_tpot_sample ? "true" : "false") << ","
            << "\"has_end_to_end_latency_sample\":"
            << (record.has_end_to_end_latency_sample ? "true" : "false") << ","
            << "\"decode_step_count\":" << record.decode_step_count << ","
            << "\"batch_issue_count\":" << record.batch_issue_count << ","
            << "\"network_wait_ps\":" << record.network_wait_ps << ","
            << "\"network_backpressure_ps\":" << record.network_backpressure_ps << ","
            << "\"kv_wait_ps\":" << record.kv_wait_ps << ","
            << "\"kv_allocation_wait_ps\":" << record.kv_allocation_wait_ps << ","
            << "\"kv_pressure_wait_ps\":" << record.kv_pressure_wait_ps << ","
            << "\"kv_remote_read_wait_ps\":" << record.kv_remote_read_wait_ps << ","
            << "\"kv_migration_wait_ps\":" << record.kv_migration_wait_ps << ","
            << "\"kv_pd_handoff_wait_ps\":" << record.kv_pd_handoff_wait_ps << ","
            << "\"kv_bytes_read\":" << record.kv_bytes_read << ","
            << "\"kv_bytes_migrated\":" << record.kv_bytes_migrated << ","
            << "\"kv_eviction_bytes\":" << record.kv_eviction_bytes << ","
            << "\"kv_source_identity\":\"" << escape_json_string(record.kv_source_identity)
            << "\",\"kv_destination_identity\":\""
            << escape_json_string(record.kv_destination_identity)
            << "\",\"dominant_kv_wait_reason\":\""
            << escape_json_string(record.dominant_kv_wait_reason) << "\","
            << "\"device_wait_ps\":" << record.device_wait_ps << ","
            << "\"collective_wait_ps\":" << record.collective_wait_ps << ","
            << "\"noncollective_network_wait_ps\":" << record.noncollective_network_wait_ps << ","
            << "\"network_wait_overlap_ps\":" << record.network_wait_overlap_ps << ","
            << "\"network_backpressure_is_alias\":true,"
            << "\"dominant_wait_reason\":\""
            << escape_json_string(record.dominant_wait_reason) << "\","
            << "\"device_profile\":\""
            << escape_json_string(record.device_profile) << "\","
            << "\"device_profile_selection\":\""
            << escape_json_string(record.device_profile_selection) << "\","
            << "\"device_profile_asset_id\":\""
            << escape_json_string(record.device_profile_asset_id) << "\","
            << "\"device_profile_claim_scope\":\""
            << escape_json_string(record.device_profile_claim_scope) << "\","
            << "\"network_profile\":\"" << escape_json_string(record.network_profile) << "\","
            << "\"network_profile_selection\":\""
            << escape_json_string(record.network_profile_selection) << "\","
            << "\"network_profile_asset_id\":\""
            << escape_json_string(record.network_profile_asset_id) << "\","
            << "\"network_profile_claim_scope\":\""
            << escape_json_string(record.network_profile_claim_scope) << "\""
            << "}";
    }
    out << "],"
        << "\"percentile_subjects\":[";
    for (size_t i = 0; i < report.percentile_subjects.size(); ++i) {
        const auto& selection = report.percentile_subjects[i];
        if (i > 0) {
            out << ",";
        }
        out << "{\"metric_kind\":\"" << escape_json_string(selection.metric_kind) << "\","
            << "\"percentile\":" << selection.percentile << ","
            << "\"value_ps\":" << selection.value_ps << ","
            << "\"selection_rule\":\"" << escape_json_string(selection.selection_rule) << "\","
            << "\"selection_semantics\":\"" << escape_json_string(selection.selection_semantics) << "\","
            << "\"selected_request_id\":\"" << escape_json_string(selection.selected_request_id) << "\","
            << "\"member_request_ids\":[";
        for (size_t member_index = 0; member_index < selection.member_request_ids.size();
             ++member_index) {
            if (member_index > 0) {
                out << ",";
            }
            out << "\"" << escape_json_string(selection.member_request_ids[member_index]) << "\"";
        }
        out << "],\"subject_refs\":" << subject_refs_to_json(selection.subject_refs) << "}";
    }
    out << "],"
        << "\"boundary_notes\":[";
    for (size_t i = 0; i < report.boundary_notes.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(report.boundary_notes[i]) << "\"";
    }
    out << "]"
        << "}";
    return out.str();
}

std::string to_json(const TraceProvenance& provenance) {
    std::ostringstream out;
    out << "{"
        << "\"source_mode\":\"" << escape_json_string(to_string(provenance.source_mode)) << "\","
        << "\"calibration_level\":\"" << escape_json_string(to_string(provenance.calibration_level)) << "\","
        << "\"allowed_claim_scope\":\"" << escape_json_string(to_string(provenance.allowed_claim_scope)) << "\","
        << "\"source_id\":\"" << escape_json_string(provenance.source_id) << "\","
        << "\"generation_path\":\"" << escape_json_string(provenance.generation_path) << "\","
        << "\"capture_or_generation_time\":\""
        << escape_json_string(provenance.capture_or_generation_time) << "\","
        << "\"upstream_tooling\":\"" << escape_json_string(provenance.upstream_tooling) << "\","
        << "\"trace_kind\":\"" << escape_json_string(provenance.trace_kind) << "\","
        << "\"notes\":[";
    for (size_t i = 0; i < provenance.notes.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(provenance.notes[i]) << "\"";
    }
    out << "]"
        << "}";
    return out.str();
}

SubsystemId subsystem_id_from_string(const std::string& value) {
    if (value == "S0") return SubsystemId::S0;
    if (value == "S1") return SubsystemId::S1;
    if (value == "S2") return SubsystemId::S2;
    if (value == "S3") return SubsystemId::S3;
    if (value == "S4") return SubsystemId::S4;
    if (value == "S5") return SubsystemId::S5;
    if (value == "S6") return SubsystemId::S6;
    if (value == "S7") return SubsystemId::S7;
    if (value == "S8") return SubsystemId::S8;
    if (value == "S9") return SubsystemId::S9;
    throw std::invalid_argument("unknown subsystem: " + value);
}

ExecutionMode execution_mode_from_string(const std::string& value) {
    if (value == "real") return ExecutionMode::Real;
    if (value == "dev") return ExecutionMode::Dev;
    throw std::invalid_argument("unknown execution mode: " + value);
}

TraceSourceMode trace_source_mode_from_string(const std::string& value) {
    if (value == "real_trace") return TraceSourceMode::RealTrace;
    if (value == "synthetic_trace") return TraceSourceMode::SyntheticTrace;
    if (value == "compatibility_harness_trace") return TraceSourceMode::CompatibilityHarnessTrace;
    return TraceSourceMode::Unknown;
}

CalibrationLevel calibration_level_from_string(const std::string& value) {
    if (value == "uncalibrated") return CalibrationLevel::Uncalibrated;
    if (value == "partially_calibrated") return CalibrationLevel::PartiallyCalibrated;
    if (value == "calibrated") return CalibrationLevel::Calibrated;
    if (value == "held_out_validated") return CalibrationLevel::HeldOutValidated;
    return CalibrationLevel::Unknown;
}

AllowedClaimScope allowed_claim_scope_from_string(const std::string& value) {
    if (value == "exploratory") return AllowedClaimScope::Exploratory;
    if (value == "comparative") return AllowedClaimScope::Comparative;
    if (value == "calibrated_prediction") return AllowedClaimScope::CalibratedPrediction;
    if (value == "held_out_validation") return AllowedClaimScope::HeldOutValidation;
    return AllowedClaimScope::Unknown;
}

bool is_valid_range(const SimulationRange& range) {
    return static_cast<int>(range.from_subsystem) <= static_cast<int>(range.to_subsystem);
}

bool is_valid_trace_source_mode(const std::string& value) {
    return value == "real_trace" ||
           value == "synthetic_trace" ||
           value == "compatibility_harness_trace";
}

bool is_valid_calibration_level(const std::string& value) {
    return value == "uncalibrated" ||
           value == "partially_calibrated" ||
           value == "calibrated" ||
           value == "held_out_validated";
}

bool is_valid_claim_scope(const std::string& value) {
    return value == "exploratory" ||
           value == "comparative" ||
           value == "calibrated_prediction" ||
           value == "held_out_validation";
}

} // namespace Core
} // namespace TileSim
