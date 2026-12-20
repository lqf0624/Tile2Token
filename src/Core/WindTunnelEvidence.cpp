#include "WindTunnelInternal.h"
#include "Core/TextSupport.h"

#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <utility>

namespace TileSim::Core {

using wind_tunnel::fidelity_resolution_record_to_json;
using wind_tunnel::range_label;
using wind_tunnel::same_trace_provenance;
using wind_tunnel::supported_trace_provenance;

std::string to_json(const S7ExecutionEnvelope &envelope) {
    std::ostringstream out;
    out << "{"
        << "\"schema_version\":\"" << escape_json_string(envelope.schema_version) << "\","
        << "\"run_id\":\"" << escape_json_string(envelope.run_id) << "\","
        << "\"envelope_id\":\"" << escape_json_string(envelope.envelope_id) << "\","
        << "\"trace_name\":\"" << escape_json_string(envelope.trace_name) << "\","
        << "\"host_path\":\"" << escape_json_string(envelope.host_path) << "\","
        << "\"range_label\":\"" << escape_json_string(envelope.range_label) << "\","
        << "\"trace_provenance\":" << TileSim::Core::to_json(envelope.trace_provenance) << ","
        << "\"trace_package_id\":\"" << escape_json_string(envelope.trace_package_id)
        << "\",\"trace_package_experiment_id\":\""
        << escape_json_string(envelope.trace_package_experiment_id)
        << "\",\"trace_package_physical_run_id\":\""
        << escape_json_string(envelope.trace_package_physical_run_id)
        << "\",\"trace_package_objects\":"
        << (envelope.trace_package_object_summary_json.empty()
                ? "{}"
                : envelope.trace_package_object_summary_json)
        << ","
        << "\"start_time_ps\":" << envelope.start_time_ps << ","
        << "\"end_time_ps\":" << envelope.end_time_ps << ","
        << "\"end_to_end_latency_us\":" << envelope.end_to_end_latency_us << ","
        << "\"runtime_event_count\":" << envelope.runtime_event_count << ","
        << "\"fabric_record_count\":" << envelope.fabric_record_count << ","
        << "\"has_runtime_event_trace\":" << (envelope.has_runtime_event_trace ? "true" : "false")
        << ","
        << "\"has_tail_cause_chain_report\":"
        << (envelope.has_tail_cause_chain_report ? "true" : "false") << ","
        << "\"partition_operations\":[";
    for (size_t i=0;i<envelope.partition_operations.size();++i) {
        if(i) out << ',';
        const auto &op=envelope.partition_operations[i];
        out << "{\"operation_id\":\"" << escape_json_string(op.contract.operation_id)
            << "\",\"fragment_id\":\"" << escape_json_string(op.contract.fragment_id)
            << "\",\"request_id\":\"" << escape_json_string(op.attributes.at("resource_owner_request_id"))
            << "\",\"resource_kind\":\"" << escape_json_string(op.contract.resource_kind)
            << "\",\"start_time_ps\":" << op.start_time_ps
            << ",\"completion_time_ps\":" << op.completion_time_ps << ",\"attributes\":{";
        bool comma=false;
        for(const auto &[key,value]:op.attributes) {
            if(comma) out << ',';
            comma=true;
            out << '\"' << escape_json_string(key) << "\":\"" << escape_json_string(value) << '\"';
        }
        out << "}}";
    }
    out << "],\"stages\":[";
    for (size_t i = 0; i < envelope.stages.size(); ++i) {
        const auto &stage = envelope.stages[i];
        if (i > 0) {
            out << ",";
        }
        out << "{" << "\"stage_id\":\"" << escape_json_string(stage.stage_id) << "\","
            << "\"subsystem\":\"" << escape_json_string(stage.subsystem) << "\","
            << "\"stage_kind\":\"" << escape_json_string(stage.stage_kind) << "\","
            << "\"detail\":\"" << escape_json_string(stage.detail) << "\","
            << "\"start_time_ps\":" << stage.start_time_ps << ","
            << "\"end_time_ps\":" << stage.end_time_ps << ",\"subject_refs\":[";
        for (size_t ref_index = 0; ref_index < stage.subject_refs.size(); ++ref_index) {
            if (ref_index > 0) {
                out << ",";
            }
            out << TileSim::Core::to_json(stage.subject_refs[ref_index]);
        }
        out << "],\"evidence_refs\":[";
        for (size_t ref_index = 0; ref_index < stage.evidence_refs.size(); ++ref_index) {
            if (ref_index > 0) {
                out << ",";
            }
            out << TileSim::Core::to_json(stage.evidence_refs[ref_index]);
        }
        out << "]}";
    }
    out << "],\"evidence_refs\":[";
    for (size_t i = 0; i < envelope.evidence_refs.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << TileSim::Core::to_json(envelope.evidence_refs[i]);
    }
    out << "]," << "\"notes\":[";
    for (size_t i = 0; i < envelope.notes.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(envelope.notes[i]) << "\"";
    }
    out << "]" << "}";
    return out.str();
}

std::string to_json(const ValidationReport &report) {
    std::ostringstream out;
    out << "{" << "\"schema_version\":\"" << escape_json_string(report.schema_version)
        << "\"," << "\"run_id\":\"" << escape_json_string(report.run_id) << "\","
        << "\"report_id\":\"" << escape_json_string(report.report_id) << "\","
        << "\"trace_name\":\"" << escape_json_string(report.trace_name) << "\","
        << "\"host_path\":\"" << escape_json_string(report.host_path) << "\","
        << "\"validation_scope\":\"" << escape_json_string(report.validation_scope) << "\","
        << "\"validation_lane\":\"" << escape_json_string(report.validation_lane) << "\","
        << "\"evidence_tier\":\"" << escape_json_string(report.evidence_tier) << "\","
        << "\"claim_scope_summary\":\"" << escape_json_string(report.claim_scope_summary) << "\","
        << "\"trace_provenance\":" << TileSim::Core::to_json(report.trace_provenance) << ","
        << "\"baseline_package_id\":\"" << escape_json_string(report.baseline_package_id) << "\","
        << "\"des_contract\":{" << "\"des_contract_state\":\""
        << escape_json_string(report.des_contract_state) << "\","
        << "\"des_required_subsystem_count\":" << report.des_required_subsystem_count << ","
        << "\"des_satisfied_subsystem_count\":" << report.des_satisfied_subsystem_count << ","
        << "\"des_contract_gaps\":[";
    for (size_t gap_index = 0; gap_index < report.des_contract_gaps.size(); ++gap_index) {
        if (gap_index > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(report.des_contract_gaps[gap_index]) << "\"";
    }
    out << "]}," << "\"resolution_control\":{" << "\"range_label\":\""
        << escape_json_string(report.resolution_range_label) << "\","
        << "\"has_downgrades\":" << (report.resolution_has_downgrades ? "true" : "false") << ","
        << "\"has_fallbacks\":" << (report.resolution_has_fallbacks ? "true" : "false") << ","
        << "\"has_not_covered\":" << (report.resolution_has_not_covered ? "true" : "false") << ","
        << "\"has_expected_absence\":"
        << (report.resolution_has_expected_absence ? "true" : "false") << ","
        << "\"downgrade_count\":" << report.resolution_downgrade_count << ","
        << "\"fallback_count\":" << report.resolution_fallback_count << ","
        << "\"not_covered_count\":" << report.resolution_not_covered_count << ","
        << "\"expected_absence_count\":" << report.resolution_expected_absence_count << ","
        << "\"dominant_resolution\":\"" << escape_json_string(report.resolution_dominant_resolution)
        << "\"," << "\"dominant_subsystem\":\""
        << escape_json_string(report.resolution_dominant_subsystem) << "\","
        << "\"dominant_detail\":\"" << escape_json_string(report.resolution_dominant_detail)
        << "\"," << "\"claim_scope_summary\":\""
        << escape_json_string(report.resolution_claim_scope_summary) << "\"" << "},"
        << "\"resolution_entries\":[";
    for (size_t i = 0; i < report.resolution_entries.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << fidelity_resolution_record_to_json(report.resolution_entries[i]);
    }
    out << "]," << "\"completeness\":" << report.completeness << "," << "\"checks\":[";
    for (size_t i = 0; i < report.checks.size(); ++i) {
        const auto &check = report.checks[i];
        if (i > 0) {
            out << ",";
        }
        out << "{" << "\"check_id\":\"" << escape_json_string(check.check_id) << "\","
            << "\"subsystem\":\"" << escape_json_string(check.subsystem) << "\"," << "\"status\":\""
            << escape_json_string(check.status) << "\"," << "\"detail\":\""
            << escape_json_string(check.detail) << "\",\"subject_refs\":[";
        for (size_t ref_index = 0; ref_index < check.subject_refs.size(); ++ref_index) {
            if (ref_index > 0) {
                out << ",";
            }
            out << TileSim::Core::to_json(check.subject_refs[ref_index]);
        }
        out << "],\"evidence_refs\":[";
        for (size_t ref_index = 0; ref_index < check.evidence_refs.size(); ++ref_index) {
            if (ref_index > 0) {
                out << ",";
            }
            out << TileSim::Core::to_json(check.evidence_refs[ref_index]);
        }
        out << "]}";
    }
    out << "]," << "\"error_budget\":[";
    for (size_t i = 0; i < report.error_budget.size(); ++i) {
        const auto &entry = report.error_budget[i];
        if (i > 0) {
            out << ",";
        }
        out << "{" << "\"metric_id\":\"" << escape_json_string(entry.metric_id) << "\","
            << "\"subsystem\":\"" << escape_json_string(entry.subsystem) << "\","
            << "\"observed_value\":" << entry.observed_value << ","
            << "\"expected_value\":" << entry.expected_value << ","
            << "\"absolute_error\":" << entry.absolute_error << ","
            << "\"tolerance\":" << entry.tolerance << "," << "\"unit\":\""
            << escape_json_string(entry.unit) << "\"," << "\"status\":\""
            << escape_json_string(entry.status) << "\"" << "}";
    }
    out << "]," << "\"benchmark_manifests\":[";
    for (size_t i = 0; i < report.benchmark_manifests.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(report.benchmark_manifests[i]) << "\"";
    }
    out << "]," << "\"calibration_inputs\":[";
    for (size_t i = 0; i < report.calibration_inputs.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(report.calibration_inputs[i]) << "\"";
    }
    out << "]," << "\"open_gaps\":[";
    for (size_t i = 0; i < report.open_gaps.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(report.open_gaps[i]) << "\"";
    }
    out << "]" << "}";
    return out.str();
}

std::string to_json(const RunBoundDesEvidence &evidence) {
    std::ostringstream out;
    out << "{\"schema_version\":\"" << escape_json_string(evidence.schema_version) << "\","
        << "\"run_id\":\"" << escape_json_string(evidence.run_id) << "\","
        << "\"requested_fidelity\":\"" << escape_json_string(evidence.requested_fidelity)
        << "\",\"resolved_fidelity\":\"" << escape_json_string(evidence.resolved_fidelity)
        << "\",\"execution_mode\":\"" << escape_json_string(evidence.execution_mode) << "\","
        << "\"fallback\":{\"policy\":\"" << escape_json_string(evidence.fallback_policy)
        << "\",\"used\":" << (evidence.fallback_used ? "true" : "false")
        << ",\"reason\":\"" << escape_json_string(evidence.fallback_reason) << "\"},"
        << "\"provenance\":" << TileSim::Core::to_json(evidence.provenance) << ","
        << "\"state_summary\":" << TileSim::Core::to_json(evidence.state_summary) << ","
        << "\"differential\":{\"compared\":"
        << (evidence.differential.compared ? "true" : "false") << ",\"matched\":"
        << (evidence.differential.matched ? "true" : "false")
        << ",\"partitioned_digest\":\""
        << escape_json_string(evidence.differential.partitioned_digest)
        << "\",\"reference_digest\":\""
        << escape_json_string(evidence.differential.reference_digest)
        << "\",\"mismatch_code\":\"" << escape_json_string(evidence.differential.mismatch_code)
        << "\"},\"stream\":{\"record_count\":" << evidence.state_summary.stream_record_count
        << ",\"total_record_count\":" << evidence.state_summary.total_stream_record_count
        << ",\"truncated\":"
        << (evidence.state_summary.stream_records_truncated ? "true" : "false")
        << ",\"records\":[";
    for (size_t index = 0; index < evidence.stream_records.size(); ++index) {
        const auto &record = evidence.stream_records[index];
        if (index > 0) {
            out << ",";
        }
        out << "{\"partition_id\":\"" << escape_json_string(record.partition_id)
            << "\",\"window_start_ps\":" << record.window_start_ps
            << ",\"window_end_ps\":" << record.window_end_ps
            << ",\"committed_event_count\":" << record.committed_event_count
            << ",\"committed_event_digest\":\""
            << escape_json_string(record.committed_event_digest) << "\"}";
    }
    out << "]},\"checkpoint\":{\"archive_schema_identity\":\""
        << escape_json_string(evidence.checkpoint.archive_schema_identity)
        << "\",\"archive_digest\":\"" << escape_json_string(evidence.checkpoint.archive_digest)
        << "\",\"partition_configuration_digest\":\""
        << escape_json_string(evidence.checkpoint.partition_configuration_digest)
        << "\",\"checkpoint_logical_time_ps\":"
        << evidence.checkpoint.checkpoint_logical_time_ps
        << ",\"committed_event_count\":" << evidence.checkpoint.committed_event_count
        << ",\"pending_event_count\":" << evidence.checkpoint.pending_event_count
        << ",\"completed_identity_count\":" << evidence.checkpoint.completed_identity_count
        << ",\"subject_version_count\":" << evidence.checkpoint.subject_version_count
        << ",\"payload_availability\":\""
        << escape_json_string(evidence.checkpoint.payload_availability)
        << "\",\"provenance\":" << TileSim::Core::to_json(evidence.checkpoint.provenance)
        << "}}";
    return out.str();
}

ContractResult validate_run_bound_des_evidence(const RunBoundDesEvidence &evidence) {
    const auto fail = [](const std::string &code, const std::string &message,
                         const std::string &path) {
        return contract_fail_closed(ErrorCategory::ContractViolation, code, message, path);
    };
    if (evidence.schema_version != kRunBoundDesEvidenceSchemaVersion) {
        return fail("F6B_UNSUPPORTED_RUN_EVIDENCE_SCHEMA",
                    "run-bound DES evidence uses an unsupported schema", "/schema_version");
    }
    if (evidence.run_id.empty()) {
        return fail("F6B_RUN_ID_REQUIRED", "run-bound DES evidence requires run_id", "/run_id");
    }
    if (evidence.requested_fidelity != "des" || evidence.resolved_fidelity != "des") {
        return fail("F6B_DES_FIDELITY_MISMATCH",
                    "partitioned DES evidence must keep requested and resolved DES explicit",
                    "/resolved_fidelity");
    }
    if (evidence.execution_mode != "partitioned_des" &&
        evidence.execution_mode != "single_process_fallback") {
        return fail("F6B_EXECUTION_MODE_UNSUPPORTED", "unsupported run-bound execution mode",
                    "/execution_mode");
    }
    if (evidence.fallback_policy != "fail_closed" &&
        evidence.fallback_policy != "single_process_reference") {
        return fail("F6B_FALLBACK_POLICY_UNSUPPORTED",
                    "run-bound DES evidence uses an unsupported fallback policy",
                    "/fallback/policy");
    }
    if (evidence.execution_mode == "partitioned_des") {
        if (evidence.fallback_used || !evidence.fallback_reason.empty() ||
            !evidence.differential.compared || !evidence.differential.matched ||
            evidence.differential.partitioned_digest.empty() ||
            evidence.differential.partitioned_digest != evidence.differential.reference_digest ||
            evidence.state_summary.committed_event_digest.empty() ||
            evidence.state_summary.committed_event_digest !=
                evidence.differential.partitioned_digest) {
            return fail("F6B_DIFFERENTIAL_NOT_CLOSED",
                        "run-bound partitioned DES must match its single-process reference",
                        "/differential");
        }
    } else {
        if (evidence.fallback_policy != "single_process_reference") {
            return fail(
                "F6B_FALLBACK_POLICY_CONTRADICTION",
                "a completed single-process fallback requires the single_process_reference policy",
                "/fallback/policy");
        }
        if (!evidence.fallback_used || evidence.fallback_reason.empty() ||
            evidence.differential.reference_digest.empty() || evidence.differential.matched ||
            evidence.differential.compared !=
                !evidence.differential.partitioned_digest.empty() ||
            evidence.differential.mismatch_code != evidence.fallback_reason ||
            evidence.differential.reference_digest !=
                evidence.state_summary.committed_event_digest) {
            return fail("F6B_FALLBACK_NOT_CLOSED",
                        "single-process fallback must expose a consistent policy outcome and bind "
                        "the selected state to its reference digest",
                        "/fallback");
        }
    }
    if (evidence.state_summary.schema_version != kPartitionedDesStateSummarySchemaVersion ||
        evidence.state_summary.stream_record_count != evidence.stream_records.size() ||
        evidence.state_summary.stream_record_count >
            evidence.state_summary.total_stream_record_count ||
        evidence.state_summary.stream_record_count > kPartitionedDesMaxStreamRecords ||
        evidence.state_summary.partition_count < 2 ||
        evidence.state_summary.partition_count > kPartitionedDesMaxPartitions ||
        evidence.state_summary.stream_records_truncated !=
            (evidence.state_summary.stream_record_count <
             evidence.state_summary.total_stream_record_count) ||
        evidence.state_summary.validation_lane != "partitioned_vs_single_process_differential" ||
        evidence.state_summary.claim_scope != "engineering_execution_consistency_only") {
        return fail("F6B_STATE_SUMMARY_INVALID", "partitioned DES state summary is inconsistent",
                    "/state_summary");
    }
    const bool partitioned_execution = evidence.execution_mode == "partitioned_des";
    if ((partitioned_execution && (evidence.state_summary.committed_event_count == 0 ||
                                   evidence.state_summary.synchronization_window_count == 0 ||
                                   evidence.state_summary.stream_record_count == 0 ||
                                   evidence.state_summary.total_stream_record_count == 0 ||
                                   evidence.state_summary.total_stream_record_count <
                                       evidence.state_summary.synchronization_window_count ||
                                   (evidence.state_summary.total_stream_record_count > 0 &&
                                    (evidence.state_summary.total_stream_record_count - 1) /
                                            evidence.state_summary.synchronization_window_count >=
                                        evidence.state_summary.partition_count))) ||
        (!partitioned_execution && (evidence.state_summary.synchronization_window_count != 0 ||
                                    evidence.state_summary.stream_record_count != 0 ||
                                    evidence.state_summary.total_stream_record_count != 0 ||
                                    evidence.state_summary.stream_records_truncated))) {
        return fail("F6B_STREAM_SUMMARY_INVALID",
                    "partition stream counts and truncation must match the selected execution mode",
                    "/state_summary/stream");
    }
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::set<std::string>> stream_windows;
    std::map<std::uint64_t, std::uint64_t> stream_window_ends;
    std::set<std::string> stream_partition_ids;
    std::optional<std::pair<std::uint64_t, std::uint64_t>> prior_stream_window;
    std::size_t returned_committed_event_count = 0;
    for (size_t index = 0; index < evidence.stream_records.size(); ++index) {
        const auto &record = evidence.stream_records[index];
        const auto window = std::make_pair(record.window_start_ps, record.window_end_ps);
        const auto existing_window_end = stream_window_ends.find(record.window_start_ps);
        if (record.partition_id.empty() || record.committed_event_digest.empty() ||
            record.committed_event_count == 0 || record.window_start_ps > record.window_end_ps ||
            record.window_start_ps > evidence.state_summary.logical_time_ps ||
            (prior_stream_window.has_value() && window < *prior_stream_window) ||
            (existing_window_end != stream_window_ends.end() &&
             existing_window_end->second != record.window_end_ps) ||
            !stream_windows[window].insert(record.partition_id).second ||
            record.committed_event_count >
                evidence.state_summary.committed_event_count - returned_committed_event_count) {
            return fail("F6B_STREAM_RECORD_INVALID",
                        "partition stream records require ordered unique identities, valid windows, "
                        "bounded counts, and nonempty digests",
                        "/stream/records/" + std::to_string(index));
        }
        stream_window_ends.emplace(record.window_start_ps, record.window_end_ps);
        stream_partition_ids.insert(record.partition_id);
        returned_committed_event_count += record.committed_event_count;
        prior_stream_window = window;
    }
    if (stream_partition_ids.size() > evidence.state_summary.partition_count ||
        stream_windows.size() > evidence.state_summary.synchronization_window_count ||
        (partitioned_execution && !evidence.state_summary.stream_records_truncated &&
         (stream_windows.size() != evidence.state_summary.synchronization_window_count ||
          returned_committed_event_count != evidence.state_summary.committed_event_count))) {
        return fail("F6B_STREAM_RECORD_SET_INVALID",
                    "the returned partition stream record set must match its complete summary",
                    "/stream/records");
    }
    if (evidence.checkpoint.archive_schema_identity !=
            kPartitionedDesCheckpointArchiveSchemaVersion ||
        evidence.checkpoint.archive_digest.empty() ||
        evidence.checkpoint.partition_configuration_digest.empty() ||
        evidence.checkpoint.checkpoint_logical_time_ps != evidence.state_summary.logical_time_ps ||
        evidence.checkpoint.committed_event_count != evidence.state_summary.committed_event_count ||
        evidence.checkpoint.pending_event_count != evidence.state_summary.pending_event_count ||
        evidence.checkpoint.completed_identity_count != evidence.checkpoint.committed_event_count ||
        evidence.checkpoint.subject_version_count == 0 ||
        evidence.checkpoint.subject_version_count > evidence.checkpoint.committed_event_count) {
        return fail("F6B_CHECKPOINT_METADATA_INVALID",
                    "checkpoint metadata must bind the selected run, including a subject-version "
                    "count bounded by committed events, without exposing its payload",
                    "/checkpoint");
    }
    if (!same_trace_provenance(evidence.provenance, evidence.state_summary.provenance) ||
        !same_trace_provenance(evidence.provenance, evidence.checkpoint.provenance)) {
        return fail("F6B_PROVENANCE_UPGRADE_REJECTED",
                    "run-bound evidence, state summary, and checkpoint must preserve complete "
                    "source provenance without substitution or promotion",
                    "/provenance");
    }
    if (!supported_trace_provenance(evidence.provenance)) {
        return fail("F6B_PROVENANCE_UPGRADE_REJECTED",
                    "run-bound source mode, calibration level, and claim scope must form a "
                    "supported provenance tuple",
                    "/provenance");
    }
    return contract_success();
}

} // namespace TileSim::Core
