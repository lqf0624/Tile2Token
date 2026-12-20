#include "WindTunnelInternal.h"
#include "Core/TextSupport.h"
#include "Core/TraceIterationEvents.h"

#include <algorithm>
#include <map>
#include <sstream>
#include <utility>

namespace TileSim::Core {

namespace wind_tunnel {

std::string range_label(const SubsystemId from, const SubsystemId to) {
    return to_string(from) + "->" + to_string(to);
}

WindTunnelArtifact &ensure_artifact(WindTunnelRunResult &result, const std::string &artifact_id) {
    for (auto &artifact : result.partial_artifacts) {
        if (artifact.artifact_id == artifact_id) {
            return artifact;
        }
    }

    WindTunnelArtifact artifact;
    artifact.artifact_id = artifact_id;
    result.partial_artifacts.push_back(artifact);
    return result.partial_artifacts.back();
}

namespace {

const WindTunnelArtifact *find_artifact(const WindTunnelRunResult &result,
                                        const std::string &artifact_id) {
    for (const auto &artifact : result.partial_artifacts) {
        if (artifact.artifact_id == artifact_id) {
            return &artifact;
        }
    }
    return nullptr;
}

std::string artifact_descriptor_to_json(const WindTunnelArtifact &artifact,
                                        const std::string &run_id) {
    std::ostringstream out;
    out << "{\"schema_version\":\"tilesim.wind_tunnel_artifact_descriptor.v1\","
        << "\"run_id\":\"" << escape_json_string(run_id) << "\","
        << "\"artifact_id\":\"" << escape_json_string(artifact.artifact_id) << "\","
        << "\"state\":\"" << escape_json_string(artifact.state) << "\","
        << "\"evidence_requirement\":\"" << escape_json_string(artifact.evidence_requirement)
        << "\"," << "\"absence_reason\":\"" << escape_json_string(artifact.absence_reason) << "\","
        << "\"detail\":\"" << escape_json_string(artifact.detail) << "\"";
    if (!artifact.payload_json.empty()) {
        out << ",\"payload\":" << artifact.payload_json;
    }
    out << "}";
    return out.str();
}

} // namespace

std::string artifact_evidence_requirement(const std::string &artifact_id) {
    if (artifact_id == "runtime_event_trace" || artifact_id == "runtime_event_summary" ||
        artifact_id == "runtime_request_summaries" || artifact_id == "runtime_analysis" ||
        artifact_id == "metrics_report" || artifact_id == "tail_cause_chain_report") {
        return "runtime_event_evidence";
    }
    if (artifact_id == "request_attribution") {
        return "dense_des_resource_and_network_evidence";
    }
    if (artifact_id == "execution_replay") {
        return "fabric_execution_timeline_and_collective_state_evidence";
    }
    if (artifact_id == "execution_envelope") {
        return "host_execution_evidence";
    }
    if (artifact_id == "validation_report") {
        return "host_validation_evidence";
    }
    if (artifact_id == "design_space_report") {
        return "metrics_validation_attribution_evidence";
    }
    if (artifact_id == "run_bound_des_evidence") {
        return "s7_partitioned_des_execution_evidence";
    }
    return "unspecified";
}

namespace {

std::string collective_step_state_json(const TileSim::Collective::CollectiveStepState state) {
    return TileSim::Collective::to_string(state);
}

} // namespace

std::string execution_replay_to_json(const std::string &run_id,
                                     const SubsystemExecutionResult &execution,
                                     const S7ResourceSemanticReport *resource_report) {
    std::vector<std::pair<std::string, const TileSim::Collective::CollectiveStep *>> plan_steps;
    uint64_t start_time_ps = 0;
    uint64_t end_time_ps = 0;
    bool has_time = false;
    if (!execution.fabric_report.timeline.empty()) {
        has_time = true;
        start_time_ps = execution.fabric_report.timeline.front().start_time_ps;
        end_time_ps = execution.fabric_report.timeline.front().finish_time_ps;
        for (const auto &record : execution.fabric_report.timeline) {
            start_time_ps = std::min(start_time_ps, record.start_time_ps);
            end_time_ps = std::max(end_time_ps, record.finish_time_ps);
        }
    }
    if (resource_report != nullptr) {
        for (const auto &[collective_id, steps] : resource_report->collective_plans) {
            for (const auto &step : steps) {
                plan_steps.emplace_back(collective_id, &step);
                if (!has_time || step.earliest_ready_time_ps < start_time_ps)
                    start_time_ps = step.earliest_ready_time_ps;
                end_time_ps = std::max(end_time_ps, step.completion_time_ps);
                has_time = true;
            }
        }
    }
    std::ostringstream out;
    out << "{\"schema_version\":\"" << kExecutionReplaySchemaVersion
        << "\",\"run_id\":\""
        << escape_json_string(run_id) << "\",\"start_time_ps\":";
    out << start_time_ps << ",\"finish_time_ps\":" << end_time_ps
        << ",\"end_time_ps\":" << end_time_ps
        << ",\"fabric\":" << execution.fabric_report.to_json() << ",\"collective_steps\":[";
    bool first = true;
    for (const auto &[collective_id, step_ptr] : plan_steps) {
        const auto &step = *step_ptr;
        if (!first) out << ',';
        first = false;
        // Fabric uses the demand identity as phase_id. Keeping the same
        // identity lets the UI join a collective step to its actual Fabric
        // record without deriving a phase from layout.
        const std::string phase_id = step.demand_id;
        out << "{\"step_id\":\"" << escape_json_string(step.step_id)
            << "\",\"collective_id\":\"" << escape_json_string(collective_id)
            << "\",\"phase_id\":\"" << escape_json_string(phase_id)
            << "\",\"phase\":\"" << escape_json_string(step.phase)
            << "\",\"round\":" << step.round << ",\"chunk\":" << step.chunk
            << ",\"start_time_ps\":" << step.earliest_ready_time_ps
            << ",\"end_time_ps\":" << step.completion_time_ps
            << ",\"source_device\":\"" << escape_json_string(step.source_endpoint)
            << "\",\"destination_device\":\""
            << escape_json_string(step.destination_endpoint) << "\",\"bytes\":"
            << step.bytes << ",\"dependencies\":[";
        for (size_t i = 0; i < step.dependency_step_ids.size(); ++i) {
            if (i) out << ',';
            out << "\"" << escape_json_string(step.dependency_step_ids[i]) << "\"";
        }
        out << "],\"state\":\"" << escape_json_string(collective_step_state_json(step.state))
            << "\"}";
    }
    out << "]}";
    return out.str();
}

std::string artifact_absence_reason(const std::string &state) {
    if (state == "expected_absence") {
        return "not_expected_for_boundary";
    }
    if (state == "unavailable") {
        return "expected_but_missing";
    }
    return "";
}

namespace {

void append_runtime_lineage(std::ostringstream& out, const S1RuntimeEvent& event) {
    if (!event.model_phase.empty())
        out << ",\"model_phase\":\"" << escape_json_string(event.model_phase) << "\"";
    if (!event.request_business_groups.empty()) {
        out << ",\"request_business_groups\":{";
        bool first_group = true;
        for (const auto& [id, group] : event.request_business_groups) {
            if (!first_group) out << ',';
            first_group = false;
            out << "\"" << escape_json_string(id) << "\":\"" << escape_json_string(group) << "\"";
        }
        out << '}';
    }
}

} // namespace

std::string runtime_event_trace_to_json(const std::string &run_id,
                                        const S1RuntimeEventTrace &trace) {
    std::ostringstream out;
    out << "{" << "\"schema_version\":\"tilesim.s1_runtime_event_trace.v1\","
        << "\"run_id\":\"" << escape_json_string(run_id) << "\","
        << "\"trace_name\":\"" << escape_json_string(trace.trace_name) << "\","
        << "\"engine_type\":\"" << escape_json_string(trace.engine_type) << "\","
        << "\"engine_semantic_version\":\""
        << escape_json_string(trace.engine_semantic_version) << "\","
        << "\"semantic_profile_applied\":"
        << (trace.semantic_profile_applied ? "true" : "false") << ","
        << "\"events\":[";
    for (size_t i = 0; i < trace.events.size(); ++i) {
        const auto &event = trace.events[i];
        if (i > 0) {
            out << ",";
        }
        out << "{" << "\"kind\":\"" << escape_json_string(to_string(event.kind)) << "\","
            << "\"request_id\":\"" << escape_json_string(event.request_id) << "\","
            << "\"batch_id\":\"" << escape_json_string(event.batch_id) << "\","
            << "\"model_execution_call_id\":\"" << escape_json_string(event.model_execution_call_id) << "\","
            << "\"iteration_id\":\"" << escape_json_string(event.iteration_id) << "\","
            << "\"batch_request_ids\":[";
        for (size_t member = 0; member < event.batch_request_ids.size(); ++member) {
            if (member > 0) {
                out << ",";
            }
            out << "\"" << escape_json_string(event.batch_request_ids[member]) << "\"";
        }
        out << "]";
        append_runtime_lineage(out, event);
        out << ","
            << "\"event_time_ps\":" << event.event_time_ps << ","
            << "\"logical_step\":" << event.logical_step << ","
            << "\"kv_tokens\":" << event.kv_tokens << ","
            << "\"active_requests\":" << event.active_requests << "," << "\"detail\":\""
            << escape_json_string(event.detail) << "\"" << "}";
    }
    out << "]}";
    return out.str();
}

std::string runtime_event_summary_to_json(const std::string &run_id,
                                          const S1RuntimeEventSummary &summary) {
    std::ostringstream out;
    out << "{" << "\"schema_version\":\"tilesim.s1_runtime_event_summary.v1\","
        << "\"run_id\":\"" << escape_json_string(run_id) << "\","
        << "\"has_events\":" << (summary.has_events ? "true" : "false") << ","
        << "\"total_events\":" << summary.total_events << ","
        << "\"arrival_events\":" << summary.arrival_events << ","
        << "\"admit_events\":" << summary.admit_events << ","
        << "\"reject_events\":" << summary.reject_events << ","
        << "\"batch_issue_events\":" << summary.batch_issue_events << ","
        << "\"decode_step_events\":" << summary.decode_step_events << ","
        << "\"kv_handoff_ready_events\":" << summary.kv_handoff_ready_events << ","
        << "\"kv_swap_ready_events\":" << summary.kv_swap_ready_events << ","
        << "\"memory_backpressure_events\":" << summary.memory_backpressure_events << ","
        << "\"fabric_backpressure_events\":" << summary.fabric_backpressure_events << ","
        << "\"kv_grow_events\":" << summary.kv_grow_events << ","
        << "\"complete_events\":" << summary.complete_events << ","
        << "\"first_event_time_ps\":" << summary.first_event_time_ps << ","
        << "\"last_event_time_ps\":" << summary.last_event_time_ps << ","
        << "\"peak_active_requests\":" << summary.peak_active_requests << ","
        << "\"scheduling_decision_events\":" << summary.scheduling_decision_events << ","
        << "\"monotonic_time_order\":" << (summary.monotonic_time_order ? "true" : "false") << ","
        << "\"contiguous_logical_steps\":" << (summary.contiguous_logical_steps ? "true" : "false")
        << ","
        << "\"has_des_ordering_evidence\":"
        << (summary.has_des_ordering_evidence ? "true" : "false") << ","
        << "\"has_memory_pressure_feedback_evidence\":"
        << (summary.has_memory_pressure_feedback_evidence ? "true" : "false") << ","
        << "\"has_fabric_backpressure_feedback_evidence\":"
        << (summary.has_fabric_backpressure_feedback_evidence ? "true" : "false") << ","
        << "\"has_fabric_backpressure_policy_recommendation\":"
        << (summary.has_fabric_backpressure_policy_recommendation ? "true" : "false") << ","
        << "\"fabric_backpressure_recommended_scheduler\":\""
        << escape_json_string(summary.fabric_backpressure_recommended_scheduler) << "\","
        << "\"fabric_backpressure_recommended_action\":\""
        << escape_json_string(summary.fabric_backpressure_recommended_action) << "\","
        << "\"fabric_backpressure_recommended_prefill_batch_limit\":"
        << summary.fabric_backpressure_recommended_prefill_batch_limit << ","
        << "\"has_fabric_backpressure_policy_application\":"
        << (summary.has_fabric_backpressure_policy_application ? "true" : "false") << ","
        << "\"fabric_backpressure_applied_scheduler\":\""
        << escape_json_string(summary.fabric_backpressure_applied_scheduler) << "\","
        << "\"fabric_backpressure_applied_first_execution_phase\":\""
        << escape_json_string(summary.fabric_backpressure_applied_first_execution_phase) << "\","
        << "\"fabric_backpressure_applied_s2_node_count\":"
        << summary.fabric_backpressure_applied_s2_node_count << ","
        << "\"has_fabric_backpressure_live_window_application\":"
        << (summary.has_fabric_backpressure_live_window_application ? "true" : "false") << ","
        << "\"fabric_backpressure_live_window_scheduler\":\""
        << escape_json_string(summary.fabric_backpressure_live_window_scheduler) << "\","
        << "\"fabric_backpressure_live_window_first_execution_phase\":\""
        << escape_json_string(summary.fabric_backpressure_live_window_first_execution_phase)
        << "\","
        << "\"fabric_backpressure_live_window_s2_node_count\":"
        << summary.fabric_backpressure_live_window_s2_node_count << ","
        << "\"fabric_backpressure_live_window_fabric_record_count\":"
        << summary.fabric_backpressure_live_window_fabric_record_count << ","
        << "\"reject_reason_counts\":{";
    size_t reject_reason_index = 0;
    for (const auto &[reason, count] : summary.reject_reason_counts) {
        if (reject_reason_index > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(reason) << "\":" << count;
        ++reject_reason_index;
    }
    out << "}" << "}";
    return out.str();
}

std::string
runtime_request_summaries_to_json(const std::string &run_id,
                                  const std::map<std::string, S1RuntimeRequestSummary> &summaries) {
    std::ostringstream out;
    out << "{" << "\"schema_version\":\"tilesim.s1_runtime_request_summaries.v1\","
        << "\"run_id\":\"" << escape_json_string(run_id) << "\","
        << "\"requests\":[";
    size_t index = 0;
    for (const auto &[request_id, summary] : summaries) {
        if (index > 0) {
            out << ",";
        }
        out << "{" << "\"request_id\":\"" << escape_json_string(request_id) << "\","
            << "\"arrived\":" << (summary.arrived ? "true" : "false") << ","
            << "\"admitted\":" << (summary.admitted ? "true" : "false") << ","
            << "\"rejected\":" << (summary.rejected ? "true" : "false") << ","
            << "\"completed\":" << (summary.completed ? "true" : "false") << ","
            << "\"reject_reason\":\"" << escape_json_string(summary.reject_reason) << "\","
            << "\"arrival_time_ps\":" << summary.arrival_time_ps << ","
            << "\"admit_time_ps\":" << summary.admit_time_ps << ","
            << "\"first_batch_issue_time_ps\":" << summary.first_batch_issue_time_ps << ","
            << "\"first_token_time_ps\":" << summary.first_token_time_ps << ","
            << "\"has_first_token_time\":" << (summary.has_first_token_time ? "true" : "false")
            << "," << "\"completion_time_ps\":" << summary.completion_time_ps << ","
            << "\"batch_issue_count\":" << summary.batch_issue_count << ","
            << "\"decode_step_count\":" << summary.decode_step_count << ","
            << "\"kv_grow_count\":" << summary.kv_grow_count << ","
            << "\"final_kv_tokens\":" << summary.final_kv_tokens << "}";
        ++index;
    }
    out << "]}";
    return out.str();
}

std::string
runtime_analysis_to_json(const std::string &run_id, const S1RuntimeEventTrace &trace,
                         const S1RuntimeEventSummary &summary,
                         const std::map<std::string, S1RuntimeRequestSummary> &request_summaries) {
    std::ostringstream out;
    out << "{" << "\"schema_version\":\"tilesim.s1_runtime_analysis.v1\","
        << "\"run_id\":\"" << escape_json_string(run_id) << "\","
        << "\"trace_name\":\"" << escape_json_string(trace.trace_name) << "\","
        << "\"summary\":" << runtime_event_summary_to_json(run_id, summary)
        << "," << "\"requests\":[";
    size_t request_index = 0;
    for (const auto &[request_id, request_summary] : request_summaries) {
        if (request_index > 0) {
            out << ",";
        }
        out << "{" << "\"request_id\":\"" << escape_json_string(request_id) << "\","
            << "\"arrived\":" << (request_summary.arrived ? "true" : "false") << ","
            << "\"admitted\":" << (request_summary.admitted ? "true" : "false") << ","
            << "\"rejected\":" << (request_summary.rejected ? "true" : "false") << ","
            << "\"completed\":" << (request_summary.completed ? "true" : "false") << ","
            << "\"reject_reason\":\"" << escape_json_string(request_summary.reject_reason) << "\","
            << "\"arrival_time_ps\":" << request_summary.arrival_time_ps << ","
            << "\"admit_time_ps\":" << request_summary.admit_time_ps << ","
            << "\"first_batch_issue_time_ps\":" << request_summary.first_batch_issue_time_ps << ","
            << "\"first_token_time_ps\":" << request_summary.first_token_time_ps << ","
            << "\"has_first_token_time\":"
            << (request_summary.has_first_token_time ? "true" : "false") << ","
            << "\"completion_time_ps\":" << request_summary.completion_time_ps << ","
            << "\"batch_issue_count\":" << request_summary.batch_issue_count << ","
            << "\"decode_step_count\":" << request_summary.decode_step_count << ","
            << "\"kv_grow_count\":" << request_summary.kv_grow_count << ","
            << "\"final_kv_tokens\":" << request_summary.final_kv_tokens << "}";
        ++request_index;
    }
    out << "]," << "\"events\":[";
    for (size_t i = 0; i < trace.events.size(); ++i) {
        const auto &event = trace.events[i];
        if (i > 0) {
            out << ",";
        }
        out << "{" << "\"kind\":\"" << escape_json_string(to_string(event.kind)) << "\","
            << "\"request_id\":\"" << escape_json_string(event.request_id) << "\","
            << "\"batch_id\":\"" << escape_json_string(event.batch_id) << "\","
            << "\"model_execution_call_id\":\"" << escape_json_string(event.model_execution_call_id) << "\","
            << "\"iteration_id\":\"" << escape_json_string(event.iteration_id) << "\","
            << "\"batch_request_ids\":[";
        for (size_t member = 0; member < event.batch_request_ids.size(); ++member) {
            if (member > 0) {
                out << ",";
            }
            out << "\"" << escape_json_string(event.batch_request_ids[member]) << "\"";
        }
        out << "]";
        append_runtime_lineage(out, event);
        out << ","
            << "\"event_time_ps\":" << event.event_time_ps << ","
            << "\"logical_step\":" << event.logical_step << ","
            << "\"kv_tokens\":" << event.kv_tokens << ","
            << "\"active_requests\":" << event.active_requests << "," << "\"detail\":\""
            << escape_json_string(event.detail) << "\"" << "}";
    }
    out << "]" << "}";
    return out.str();
}

} // namespace wind_tunnel

using wind_tunnel::artifact_descriptor_to_json;
using wind_tunnel::find_artifact;

std::string to_json(const WindTunnelRunSummary &summary) {
    std::ostringstream out;
    out << "{" << "\"run_id\":\"" << escape_json_string(summary.run_id) << "\","
        << "\"trace_name\":\"" << escape_json_string(summary.trace_name) << "\","
        << "\"range_label\":\"" << escape_json_string(summary.range_label) << "\","
        << "\"host_path\":\"" << escape_json_string(summary.host_path) << "\","
        << "\"execution_path\":\"" << escape_json_string(summary.execution_path) << "\","
        << "\"preferred_entrypoint\":\"" << escape_json_string(summary.preferred_entrypoint)
        << "\"," << "\"end_to_end_latency_us\":" << summary.end_to_end_latency_us << ","
        << "\"runtime_event_count\":" << summary.runtime_event_count << ","
        << "\"fabric_record_count\":" << summary.fabric_record_count << ","
        << "\"validation_completeness\":" << summary.validation_completeness << ","
        << "\"has_tail_attribution\":" << (summary.has_tail_attribution ? "true" : "false") << "}";
    return out.str();
}

std::string to_json(const WindTunnelRunResult &result) {
    std::ostringstream out;
    out << "{" << "\"report_kind\":\"wind_tunnel_run_result\","
        << "\"contract_version\":\"wind_tunnel.run.v1alpha1\"," << "\"status\":\""
        << escape_json_string(result.status) << "\"," << "\"error_code\":\""
        << escape_json_string(result.error_code) << "\"," << "\"cause\":\""
        << escape_json_string(result.cause) << "\"," << "\"next_action\":\""
        << escape_json_string(result.next_action) << "\","
        << "\"completeness\":" << result.completeness << ","
        << "\"summary\":" << TileSim::Core::to_json(result.summary) << ","
        << "\"resolved_fidelity_profile\":"
        << TileSim::Core::to_json(result.resolved_fidelity_profile) << ","
        << "\"multi_granularity_profile\":"
        << TileSim::Core::to_json(result.multi_granularity_profile) << ","
        << "\"bottleneck_report\":" << TileSim::Core::to_json(result.bottleneck_report) << ","
        << "\"design_space_report\":" << TileSim::Core::to_json(result.design_space_report) << ","
        << "\"artifacts\":[";
    for (size_t i = 0; i < result.partial_artifacts.size(); ++i) {
        const auto &artifact = result.partial_artifacts[i];
        if (i > 0) {
            out << ",";
        }
        out << "{" << "\"artifact_id\":\"" << escape_json_string(artifact.artifact_id) << "\","
            << "\"state\":\"" << escape_json_string(artifact.state) << "\","
            << "\"evidence_requirement\":\"" << escape_json_string(artifact.evidence_requirement)
            << "\"," << "\"absence_reason\":\"" << escape_json_string(artifact.absence_reason)
            << "\"," << "\"detail\":\"" << escape_json_string(artifact.detail) << "\"" << "}";
    }
    out << "]" << "}";
    return out.str();
}

bool write_wind_tunnel_artifacts(const WindTunnelRunResult &result,
                                 const WindTunnelArtifactOutput &output,
                                 std::string *error_message) {
    const struct {
        const char *artifact_id;
        const std::string *path;
    } targets[] = {
        {"runtime_event_trace", &output.runtime_event_trace_path},
        {"runtime_event_summary", &output.runtime_event_summary_path},
        {"runtime_request_summaries", &output.runtime_request_summaries_path},
        {"runtime_analysis", &output.runtime_analysis_path},
        {"metrics_report", &output.metrics_report_path},
        {"tail_cause_chain_report", &output.tail_cause_chain_report_path},
        {"request_attribution", &output.request_attribution_path},
        {"execution_replay", &output.execution_replay_path},
        {"execution_envelope", &output.execution_envelope_path},
        {"validation_report", &output.validation_report_path},
        {"design_space_report", &output.design_space_report_path},
        {"run_bound_des_evidence", &output.run_bound_des_evidence_path},
    };

    for (const auto &target : targets) {
        if (target.path->empty()) {
            continue;
        }

        const WindTunnelArtifact *artifact = find_artifact(result, target.artifact_id);
        if (artifact == nullptr) {
            if (error_message != nullptr) {
                *error_message =
                    std::string("artifact ") + target.artifact_id + " was not requested";
            }
            return false;
        }
        if (artifact->state == "expected_absence") {
            if (!write_text_file(*target.path,
                                 artifact_descriptor_to_json(*artifact, result.summary.run_id))) {
                if (error_message != nullptr) {
                    *error_message = std::string("failed to write artifact ") + target.artifact_id +
                                     " to " + *target.path;
                }
                return false;
            }
            continue;
        }
        if (artifact->state != "ready") {
            if (error_message != nullptr) {
                *error_message = std::string("artifact ") + target.artifact_id + " is " +
                                 artifact->state + ": " + artifact->detail;
            }
            return false;
        }
        if (!write_text_file(*target.path, artifact->payload_json)) {
            if (error_message != nullptr) {
                *error_message = std::string("failed to write artifact ") + target.artifact_id +
                                 " to " + *target.path;
            }
            return false;
        }
    }

    return true;
}

} // namespace TileSim::Core
