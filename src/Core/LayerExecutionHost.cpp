#include "LayerAdapterInternal.h"
#include "Core/DenseModelExecution.h"
#include "Core/RuntimeBatchLowering.h"
#include "S0_Workload/WorkloadConverter.h"
#include "S9_Metrics/EvidenceContracts.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace TileSim::Core {

namespace {

std::string runtime_model_call_id(const std::string &trace_identity,
                                  const S2ExecutionNode &node) {
    return node.model_execution_call_id.empty()
               ? trace_identity + "::model_call::" + node.node_id
               : node.model_execution_call_id;
}

std::vector<RuntimeKvPressureWindow>
build_runtime_kv_pressure_windows(const std::vector<ResourceFeedback> &feedback,
                                  const S2ExecutionTrace &execution_trace,
                                  const S1RuntimeTrace &runtime_trace) {
    if (feedback.empty() || runtime_trace.requests.empty()) {
        return {};
    }
    std::set<std::string> runtime_request_ids;
    for (const auto &request : runtime_trace.requests) {
        runtime_request_ids.insert(request.request_id);
    }
    const std::string trace_identity =
        execution_trace.trace_name.empty() ? "s2_resource_trace" : execution_trace.trace_name;
    const std::string owner_prefix = trace_identity + "::request::";
    const auto normalize_owner = [&](const ResourceFeedback &item) {
        if (item.request_id.compare(0, owner_prefix.size(), owner_prefix) == 0) {
            std::string request_id = item.request_id.substr(owner_prefix.size());
            if (runtime_request_ids.find(request_id) != runtime_request_ids.end()) {
                return request_id;
            }
        }
        for (const auto &node : execution_trace.nodes) {
            for (size_t index = 0; index < node.collectives.size(); ++index) {
                const std::string fragment_id =
                    node.node_id + "::resource_" + std::to_string(index);
                const std::string &request_id = node.collectives[index].request_id;
                if (fragment_id == item.fragment_id &&
                    runtime_request_ids.find(request_id) != runtime_request_ids.end()) {
                    return request_id;
                }
            }
        }
        return std::string{};
    };

    std::vector<ResourceFeedback> pressure_feedback;
    for (const auto &item : feedback) {
        if (item.kind == ResourceFeedbackKind::KvPressureChanged) {
            pressure_feedback.push_back(item);
        }
    }
    std::stable_sort(pressure_feedback.begin(), pressure_feedback.end(),
                     [](const ResourceFeedback &lhs, const ResourceFeedback &rhs) {
                         return lhs.event_time_ps < rhs.event_time_ps;
                     });

    std::vector<RuntimeKvPressureWindow> windows;
    bool window_open = false;
    for (const auto &item : pressure_feedback) {
        if (item.pressure_active) {
            if (window_open) {
                continue;
            }
            const std::string request_id = normalize_owner(item);
            if (request_id.empty()) {
                continue;
            }
            RuntimeKvPressureWindow window;
            window.request_id = request_id;
            window.pressure_time_ps = item.event_time_ps;
            windows.push_back(std::move(window));
            window_open = true;
            continue;
        }
        if (!window_open) {
            continue;
        }
        auto &window = windows.back();
        window.relief_time_ps = std::max(window.pressure_time_ps, item.event_time_ps);
        window.has_relief_time = true;
        window_open = false;
    }
    return windows;
}

std::vector<RuntimeNetworkPressureWindow> build_runtime_network_pressure_windows(
    const std::vector<Fabric::ExecutionRecord> &timeline) {
    std::vector<RuntimeNetworkPressureWindow> intervals;
    for (const auto &record : timeline) {
        if (record.elapsed_time_includes_queue_delay) {
            for (const auto &interval : layer_detail::explicit_queue_wait_intervals(record)) {
                if (interval.second > interval.first)
                    intervals.push_back({interval.first, interval.second, true});
            }
        } else if (record.queue_delay_ps > 0 && record.start_time_ps > 0) {
            const uint64_t pressure_time =
                record.start_time_ps >= record.queue_delay_ps
                    ? record.start_time_ps - record.queue_delay_ps
                    : record.release_time_ps;
            if (pressure_time < record.start_time_ps) {
                intervals.push_back({pressure_time, record.start_time_ps, true});
            }
        }
    }
    std::sort(intervals.begin(), intervals.end(), [](const auto &lhs, const auto &rhs) {
        if (lhs.pressure_time_ps != rhs.pressure_time_ps) {
            return lhs.pressure_time_ps < rhs.pressure_time_ps;
        }
        return lhs.relief_time_ps < rhs.relief_time_ps;
    });
    std::vector<RuntimeNetworkPressureWindow> merged;
    for (const auto &interval : intervals) {
        if (merged.empty() || interval.pressure_time_ps > merged.back().relief_time_ps) {
            merged.push_back(interval);
            continue;
        }
        merged.back().relief_time_ps =
            std::max(merged.back().relief_time_ps, interval.relief_time_ps);
    }
    return merged;
}

std::vector<RuntimeBatchCompletionConstraint> build_runtime_batch_completion_constraints(
    const std::vector<TileSim::Runtime::RuntimeTrigger> &triggers,
    const S2ExecutionTrace &execution_trace,
    const std::map<std::string, uint64_t> &node_release_times_ps) {
    const std::string trace_identity =
        execution_trace.trace_name.empty() ? "s2_resource_trace" : execution_trace.trace_name;
    std::vector<RuntimeBatchCompletionConstraint> constraints;
    constraints.reserve(execution_trace.nodes.size());
    for (const auto &node : execution_trace.nodes) {
        const std::string call_id = runtime_model_call_id(trace_identity, node);
        const auto trigger_it =
            std::find_if(triggers.begin(), triggers.end(), [&](const auto &trigger) {
                return trigger.kind ==
                           TileSim::Runtime::RuntimeTriggerKind::ModelExecutionCompleted &&
                       trigger.completed_call_id == call_id;
            });
        if (trigger_it == triggers.end()) {
            throw std::runtime_error("resource completion constraint missing for " + call_id);
        }
        const auto release_it = node_release_times_ps.find(node.node_id);
        if (release_it == node_release_times_ps.end()) {
            throw std::runtime_error("runtime batch issue time missing for " + node.node_id);
        }
        if (trigger_it->event_time_ps < release_it->second) {
            throw std::runtime_error("resource completion precedes runtime batch issue for " +
                                     node.node_id);
        }
        constraints.push_back({node.node_id, trigger_it->event_time_ps - release_it->second});
    }
    std::sort(constraints.begin(), constraints.end(),
              [](const auto &lhs, const auto &rhs) { return lhs.batch_id < rhs.batch_id; });
    return constraints;
}

bool same_pressure_windows(const std::vector<RuntimeKvPressureWindow> &lhs,
                           const std::vector<RuntimeKvPressureWindow> &rhs) {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (size_t index = 0; index < lhs.size(); ++index) {
        if (lhs[index].request_id != rhs[index].request_id ||
            lhs[index].pressure_time_ps != rhs[index].pressure_time_ps ||
            lhs[index].relief_time_ps != rhs[index].relief_time_ps ||
            lhs[index].has_relief_time != rhs[index].has_relief_time) {
            return false;
        }
    }
    return true;
}

bool same_network_pressure_windows(const std::vector<RuntimeNetworkPressureWindow> &lhs,
                                   const std::vector<RuntimeNetworkPressureWindow> &rhs) {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (size_t index = 0; index < lhs.size(); ++index) {
        if (lhs[index].pressure_time_ps != rhs[index].pressure_time_ps ||
            lhs[index].relief_time_ps != rhs[index].relief_time_ps ||
            lhs[index].has_relief_time != rhs[index].has_relief_time) {
            return false;
        }
    }
    return true;
}

bool same_completion_constraints(const std::vector<RuntimeBatchCompletionConstraint> &lhs,
                                 const std::vector<RuntimeBatchCompletionConstraint> &rhs) {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (size_t index = 0; index < lhs.size(); ++index) {
        if (lhs[index].batch_id != rhs[index].batch_id ||
            lhs[index].service_time_ps != rhs[index].service_time_ps) {
            return false;
        }
    }
    return true;
}

void apply_resource_completion_triggers(
    S1RuntimeEventTrace& trace,
    const S2ExecutionTrace& execution_trace,
    const std::vector<TileSim::Runtime::RuntimeTrigger>& triggers,
    const std::vector<ResourceFeedback>& resource_feedback) {
    if (trace.events.empty() || execution_trace.nodes.empty()) {
        return;
    }

    const std::string trace_identity = execution_trace.trace_name.empty()
                                           ? "s2_resource_trace"
                                           : execution_trace.trace_name;
    std::map<std::string, uint64_t> completion_times_ps;
    for (const auto& node : execution_trace.nodes) {
        const std::string call_id = runtime_model_call_id(trace_identity, node);
        const auto trigger_it = std::find_if(
            triggers.begin(), triggers.end(), [&](const auto& trigger) {
                return trigger.kind ==
                           TileSim::Runtime::RuntimeTriggerKind::ModelExecutionCompleted &&
                       trigger.completed_call_id == call_id;
            });
        if (trigger_it == triggers.end()) {
            throw std::runtime_error(
                "resource-semantic runtime completion trigger missing for " + call_id);
        }
        completion_times_ps[node.node_id] = trigger_it->event_time_ps;
    }

    std::map<std::string, std::string> handoff_ids_by_fragment;
    for (const auto& node : execution_trace.nodes) {
        if (node.kv_handoff_id.empty()) {
            continue;
        }
        for (size_t index = 0; index < node.collectives.size(); ++index) {
            handoff_ids_by_fragment[node.node_id + "::resource_" + std::to_string(index)] =
                node.kv_handoff_id;
        }
    }

    std::map<std::string, uint64_t> handoff_ready_times_by_id;
    for (const auto& feedback : resource_feedback) {
        if (feedback.kind != ResourceFeedbackKind::PdHandoffReady) {
            continue;
        }
        const auto handoff_id_it = handoff_ids_by_fragment.find(feedback.fragment_id);
        if (handoff_id_it == handoff_ids_by_fragment.end()) {
            throw std::runtime_error(
                "resource-semantic PD handoff feedback cannot be mapped to an S2 node: " +
                feedback.fragment_id);
        }
        auto& handoff_time_ps = handoff_ready_times_by_id[handoff_id_it->second];
        handoff_time_ps = std::max(handoff_time_ps, feedback.event_time_ps);
    }

    std::map<std::string, uint64_t> handoff_ready_times_by_request;
    for (auto& event : trace.events) {
        if (event.kind != RuntimeEventKind::KVHandoffReady || event.detail.empty()) {
            continue;
        }
        const auto handoff_it = handoff_ready_times_by_id.find(event.detail);
        if (handoff_it == handoff_ready_times_by_id.end()) {
            continue;
        }
        event.event_time_ps = std::max(event.event_time_ps, handoff_it->second);
        auto& request_time_ps = handoff_ready_times_by_request[event.request_id];
        request_time_ps = std::max(request_time_ps, event.event_time_ps);
    }
    for (auto& event : trace.events) {
        if (event.kind != RuntimeEventKind::Admit) {
            continue;
        }
        const auto handoff_it = handoff_ready_times_by_request.find(event.request_id);
        if (handoff_it != handoff_ready_times_by_request.end()) {
            event.event_time_ps = std::max(event.event_time_ps, handoff_it->second);
        }
    }

    std::map<std::string, uint64_t> original_issue_times_ps;
    std::map<std::string, uint64_t> handoff_issue_floors_ps;
    for (const auto& event : trace.events) {
        if (event.kind == RuntimeEventKind::BatchIssue && !event.batch_id.empty()) {
            original_issue_times_ps[event.batch_id] = event.event_time_ps;
        }
        const auto handoff_it = handoff_ready_times_by_request.find(event.request_id);
        if (!event.batch_id.empty() && handoff_it != handoff_ready_times_by_request.end()) {
            auto& issue_floor_ps = handoff_issue_floors_ps[event.batch_id];
            issue_floor_ps = std::max(issue_floor_ps, handoff_it->second);
        }
    }

    std::map<std::string, uint64_t> issue_times_ps;
    for (const auto& node : execution_trace.nodes) {
        uint64_t issue_time_ps = 0;
        const auto original_it = original_issue_times_ps.find(node.node_id);
        if (original_it != original_issue_times_ps.end()) {
            issue_time_ps = original_it->second;
        }
        const auto handoff_floor_it = handoff_issue_floors_ps.find(node.node_id);
        if (handoff_floor_it != handoff_issue_floors_ps.end()) {
            issue_time_ps = std::max(issue_time_ps, handoff_floor_it->second);
        }
        for (const auto& dependency : node.dependencies) {
            const auto completion_it = completion_times_ps.find(dependency);
            if (completion_it == completion_times_ps.end()) {
                throw std::runtime_error(
                    "resource-semantic runtime dependency completion missing for " + dependency);
            }
            issue_time_ps = std::max(issue_time_ps, completion_it->second);
        }
        issue_times_ps[node.node_id] = issue_time_ps;
    }

    for (auto& event : trace.events) {
        if (event.batch_id.empty()) {
            continue;
        }
        const auto issue_it = issue_times_ps.find(event.batch_id);
        const auto completion_it = completion_times_ps.find(event.batch_id);
        if (issue_it == issue_times_ps.end() || completion_it == completion_times_ps.end()) {
            continue;
        }
        if (event.kind == RuntimeEventKind::BatchIssue) {
            event.event_time_ps = std::max(event.event_time_ps, issue_it->second);
        } else if (event.kind == RuntimeEventKind::DecodeStep ||
                   event.kind == RuntimeEventKind::KVGrow ||
                   event.kind == RuntimeEventKind::Complete) {
            event.event_time_ps = std::max(event.event_time_ps, completion_it->second);
        }
    }

    std::stable_sort(trace.events.begin(), trace.events.end(),
                     [](const auto& lhs, const auto& rhs) {
                         if (lhs.event_time_ps != rhs.event_time_ps) {
                             return lhs.event_time_ps < rhs.event_time_ps;
                         }
                         return lhs.logical_step < rhs.logical_step;
                     });
    for (size_t index = 0; index < trace.events.size(); ++index) {
        trace.events[index].logical_step = static_cast<uint64_t>(index);
    }
}

S7ExecutionEnvelope build_execution_envelope(const S7HostRequest &request,
                                             const SubsystemExecutionResult &result,
                                             bool has_tail_cause_chain_report,
                                             const TailCauseChainReport *tail_cause_chain_report) {
    S7ExecutionEnvelope envelope;
    envelope.trace_name = !result.runtime_event_trace.trace_name.empty()
                              ? result.runtime_event_trace.trace_name
                              : result.fabric_report.scenario_name;
    envelope.envelope_id =
        envelope.trace_name.empty() ? "s7-envelope" : envelope.trace_name + "-envelope";
    envelope.range_label = to_string(request.execution_request.range.from_subsystem) + "->" +
                           to_string(request.execution_request.range.to_subsystem);
    envelope.trace_provenance = request.execution_request.trace_provenance;
    envelope.end_to_end_latency_us = result.fabric_report.end_to_end_latency_us;
    envelope.runtime_event_count = result.runtime_event_summary.total_events;
    envelope.fabric_record_count = static_cast<uint64_t>(result.fabric_report.timeline.size());
    envelope.has_runtime_event_trace = result.has_runtime_event_trace;
    envelope.has_tail_cause_chain_report = has_tail_cause_chain_report;

    uint64_t start_time_ps = 0;
    uint64_t end_time_ps = 0;
    bool has_time_window = false;
    if (result.has_runtime_event_trace && result.runtime_event_summary.has_events) {
        start_time_ps = result.runtime_event_summary.first_event_time_ps;
        end_time_ps = result.runtime_event_summary.last_event_time_ps;
        has_time_window = true;
    } else if (!result.fabric_report.timeline.empty()) {
        start_time_ps = result.fabric_report.timeline.front().start_time_ps;
        end_time_ps = result.fabric_report.timeline.front().finish_time_ps;
        for (const auto& record : result.fabric_report.timeline) {
            if (record.start_time_ps < start_time_ps) {
                start_time_ps = record.start_time_ps;
            }
            if (record.finish_time_ps > end_time_ps) {
                end_time_ps = record.finish_time_ps;
            }
        }
        has_time_window = true;
    }
    envelope.start_time_ps = start_time_ps;
    envelope.end_time_ps = end_time_ps;

    S7ExecutionEnvelopeStage ingress_stage;
    ingress_stage.stage_id = "s7_ingress";
    ingress_stage.subsystem = "S7";
    ingress_stage.stage_kind = "host_ingress";
    ingress_stage.detail = "Accepted preferred execution path for " + envelope.range_label;
    ingress_stage.start_time_ps = start_time_ps;
    ingress_stage.end_time_ps = start_time_ps;
    envelope.stages.push_back(ingress_stage);

    if (result.has_runtime_event_trace && result.runtime_event_summary.has_events) {
        S7ExecutionEnvelopeStage runtime_stage;
        runtime_stage.stage_id = "s1_runtime";
        runtime_stage.subsystem = "S1";
        runtime_stage.stage_kind = "runtime_event_window";
        std::string runtime_mode_detail = " in explicit legacy compatibility mode.";
        if (result.runtime_event_trace.semantic_profile_applied) {
            runtime_mode_detail = " with its versioned semantic profile.";
        } else if (result.runtime_event_trace.engine_type != "legacy_generic") {
            runtime_mode_detail = " in versioned observed replay mode.";
        }
        runtime_stage.detail =
            "Observed " + std::to_string(result.runtime_event_summary.total_events) +
            " runtime events through " + result.runtime_event_trace.engine_type + "@" +
            result.runtime_event_trace.engine_semantic_version + runtime_mode_detail;
        runtime_stage.start_time_ps = result.runtime_event_summary.first_event_time_ps;
        runtime_stage.end_time_ps = result.runtime_event_summary.last_event_time_ps;
        envelope.stages.push_back(runtime_stage);
    }

    if (layer_detail::boundary_expects_resource_convergence(request.execution_request)) {
        uint64_t convergence_start_time_ps = start_time_ps;
        uint64_t convergence_end_time_ps = start_time_ps;
        if (!result.fabric_report.timeline.empty()) {
            convergence_end_time_ps = result.fabric_report.timeline.front().start_time_ps;
            for (const auto& record : result.fabric_report.timeline) {
                if (record.start_time_ps < convergence_end_time_ps) {
                    convergence_end_time_ps = record.start_time_ps;
                }
            }
        }
        if (convergence_end_time_ps < convergence_start_time_ps) {
            convergence_end_time_ps = convergence_start_time_ps;
        }

        S7ExecutionEnvelopeStage convergence_stage;
        convergence_stage.stage_id = "s3_s4_s5_resource_convergence";
        convergence_stage.subsystem = "S3/S4/S5";
        convergence_stage.stage_kind = "resource_convergence";
        convergence_stage.detail =
            "Converged peer resource semantics into S6 request timing and annotations.";
        convergence_stage.start_time_ps = convergence_start_time_ps;
        convergence_stage.end_time_ps = convergence_end_time_ps;
        envelope.stages.push_back(convergence_stage);
    }

    if (!result.fabric_report.timeline.empty()) {
        S7ExecutionEnvelopeStage fabric_stage;
        fabric_stage.stage_id = "s6_fabric";
        fabric_stage.subsystem = "S6";
        fabric_stage.stage_kind = "fabric_realization";
        fabric_stage.detail =
            "Observed " + std::to_string(result.fabric_report.timeline.size()) + " fabric execution record(s).";
        fabric_stage.start_time_ps = start_time_ps;
        fabric_stage.end_time_ps = end_time_ps;
        envelope.stages.push_back(fabric_stage);
    }

    if (has_tail_cause_chain_report && tail_cause_chain_report != nullptr) {
        S7ExecutionEnvelopeStage attribution_stage;
        attribution_stage.stage_id = "s9_tail_attribution";
        attribution_stage.subsystem = "S9";
        attribution_stage.stage_kind = "tail_attribution";
        attribution_stage.detail =
            "Attached TailCauseChainReport for " + tail_cause_chain_report->explained_entity_id;
        attribution_stage.start_time_ps = end_time_ps;
        attribution_stage.end_time_ps = end_time_ps;
        envelope.stages.push_back(attribution_stage);
    }

    envelope.notes.push_back("Execution envelope is a host artifact, not a canonical subsystem trace.");
    if (result.has_runtime_event_trace) {
        envelope.notes.push_back(
            "Runtime semantic identity: " + result.runtime_event_trace.engine_type + "@" +
            result.runtime_event_trace.engine_semantic_version +
            (result.runtime_event_trace.semantic_profile_applied ? "; profile_applied=true"
                                                                 : "; profile_applied=false"));
    }
    if (!has_time_window) {
        envelope.notes.push_back("No stable time window was available; envelope uses default zero timestamps.");
    }
    if (!has_tail_cause_chain_report) {
        envelope.notes.push_back("Tail attribution was not attached to this host result.");
    }
    return envelope;
}

} // namespace

S7HostResult S7Host::execute(const S7HostRequest& input) const {
    S7HostRequest request = input;
    request.execution_request = layer_detail::with_selected_runtime_input(input.execution_request);
    S7HostResult host_result;
    const auto maybe_log = [&](const std::string& message) {
        if (request.enable_event_log) {
            host_result.event_log.push_back(message);
        }
    };
    maybe_log(
        "S7 host accepted range " +
        to_string(request.execution_request.range.from_subsystem) + " -> " +
        to_string(request.execution_request.range.to_subsystem));

    const auto& dense_trace = request.execution_request.s1_trace;
    const bool dense_mode = dense_trace.dense_execution.enabled();
    if (!dense_mode && (request.dense_snapshot || !request.dense_snapshot_input_file.empty() || request.dense_stop_time_ps != UINT64_MAX ||
                        request.dense_max_new_events != UINT64_MAX))
        throw std::runtime_error("DENSE_JOINT_CONTROL_REQUIRES_DENSE_RUNTIME");
    if (!dense_mode &&
        (dense_trace.policy.runtime_prefill_service_ps || dense_trace.policy.runtime_prefill_dispatch_ps ||
         dense_trace.policy.runtime_decode_dispatch_ps ||
         dense_trace.policy.runtime_decode_service_ps || dense_trace.policy.request_boundary_cost.enabled()))
        throw std::runtime_error("RUNTIME_SERVICE_REQUIRES_DENSE_DES");
    if (request.enable_request_attribution && !dense_mode)
        throw std::runtime_error("REQUEST_ATTRIBUTION_REQUIRES_DENSE_DES_EVIDENCE");
    if (!dense_mode && !request.execution_request.iteration_event_program.empty())
        throw std::runtime_error("TRACE_ITERATION_EVENTS_REQUIRE_DENSE_RUNTIME");
    if (!dense_mode && (!request.execution_request.execution_partition_program.empty() ||
                        !request.execution_request.kv_event_program.empty() ||
                        !request.execution_request.network_event_program.empty()))
        throw std::runtime_error("PARTITION_PROGRAM_REQUIRES_DENSE_RUNTIME");
    if (dense_mode) {
        host_result = execute_dense_runtime(request, dense_trace);
    } else {
        const bool use_s7_resource_fabric =
            request.execution_request.range.to_subsystem == SubsystemId::S6 &&
            ((request.execution_request.range.from_subsystem == SubsystemId::S0 &&
              !request.execution_request.s0_trace.requests.empty()) ||
             (request.execution_request.range.from_subsystem == SubsystemId::S1 &&
              !request.execution_request.s1_trace.requests.empty()) ||
             (request.execution_request.range.from_subsystem == SubsystemId::S2 &&
              !request.execution_request.s2_trace.nodes.empty()));
        SubsystemExecutionRequest hosted_execution_request = request.execution_request;
        hosted_execution_request.defer_fabric_execution_to_s7 = use_s7_resource_fabric;
        RangeExecutor executor;
        host_result.execution_result = executor.execute(hosted_execution_request);
        maybe_log("S7 host executed preferred steady-state path via RangeExecutor");

        SubsystemExecutionRequest resource_request = request.execution_request;
        std::map<std::string, uint64_t> resource_node_release_times_ps;
        std::map<std::string, std::vector<std::string>> completed_request_ids_by_node;
        RuntimeBatchLowering runtime_lowering;
        S1RuntimeTrace runtime_source_trace;
        bool has_runtime_source_trace = false;

        const auto apply_runtime_lowering = [&](const RuntimeLoweringResult &lowering_result,
                                                const bool replace_runtime_events) {
            resource_request.s2_trace = lowering_result.s2_trace;
            resource_node_release_times_ps.clear();
            completed_request_ids_by_node.clear();
            for (const auto &event : lowering_result.event_trace.events) {
                if (event.kind == RuntimeEventKind::BatchIssue && !event.batch_id.empty()) {
                    resource_node_release_times_ps[event.batch_id] = event.event_time_ps;
                }
                if (event.kind == RuntimeEventKind::Complete && !event.batch_id.empty()) {
                    completed_request_ids_by_node[event.batch_id].push_back(event.request_id);
                }
            }
            if (replace_runtime_events) {
                host_result.execution_result.runtime_event_trace = lowering_result.event_trace;
                host_result.execution_result.runtime_event_summary =
                    summarize(lowering_result.event_trace);
                host_result.execution_result.runtime_request_summaries =
                    summarize_by_request(lowering_result.event_trace);
                host_result.execution_result.has_runtime_event_trace = true;
            }
        };

        if (resource_request.range.to_subsystem == SubsystemId::S6 &&
            resource_request.s2_trace.nodes.empty()) {
            if (resource_request.range.from_subsystem == SubsystemId::S1 &&
                !resource_request.s1_trace.requests.empty()) {
                runtime_source_trace = resource_request.s1_trace;
                has_runtime_source_trace = true;
            } else if (resource_request.range.from_subsystem == SubsystemId::S0 &&
                       !resource_request.s0_trace.requests.empty()) {
                TileSim::Workload::WorkloadToRuntimeTraceConverter converter;
                runtime_source_trace = converter.convert(resource_request.s0_trace);
                has_runtime_source_trace = true;
            }
            if (has_runtime_source_trace) {
                apply_runtime_lowering(runtime_lowering.lower_with_events(runtime_source_trace), false);
            }
        }
        if (!resource_request.s2_trace.nodes.empty() &&
            resource_request.range.to_subsystem == SubsystemId::S6) {
            host_result.resource_semantic_report =
                execute_s2_resource_semantics(resource_request, resource_node_release_times_ps,
                                              completed_request_ids_by_node,
                                              !has_runtime_source_trace ||
                                                  request.enable_execution_replay);
            host_result.has_resource_semantic_report = true;

            if (has_runtime_source_trace) {
                const size_t max_feedback_iterations =
                    runtime_source_trace.requests.size() + resource_request.s2_trace.nodes.size() + 8;
                bool feedback_converged = false;
                bool rebuilt_from_pressure = false;
                bool rebuilt_from_network_pressure = false;
                bool rebuilt_from_completion = false;
                for (size_t iteration = 0; iteration < max_feedback_iterations; ++iteration) {
                    const auto pressure_windows = build_runtime_kv_pressure_windows(
                        host_result.resource_semantic_report.feedback, resource_request.s2_trace,
                        runtime_source_trace);
                    const auto network_pressure_windows = build_runtime_network_pressure_windows(
                        host_result.resource_semantic_report.fabric_timeline);
                    std::vector<RuntimeBatchCompletionConstraint> completion_constraints;
                    if (host_result.resource_semantic_report.result.succeeded()) {
                        completion_constraints = build_runtime_batch_completion_constraints(
                            host_result.resource_semantic_report.runtime_triggers,
                            resource_request.s2_trace, resource_node_release_times_ps);
                    }
                    if (pressure_windows.empty() && network_pressure_windows.empty() &&
                        completion_constraints.empty()) {
                        break;
                    }

                    rebuilt_from_pressure = rebuilt_from_pressure || !pressure_windows.empty();
                    rebuilt_from_network_pressure =
                        rebuilt_from_network_pressure || !network_pressure_windows.empty();
                    rebuilt_from_completion =
                        rebuilt_from_completion || !completion_constraints.empty();
                    const RuntimeLoweringResult rebuilt = runtime_lowering.lower_with_events(
                        runtime_source_trace, pressure_windows, completion_constraints,
                        network_pressure_windows);
                    apply_runtime_lowering(rebuilt, true);
                    host_result.resource_semantic_report =
                        execute_s2_resource_semantics(resource_request, resource_node_release_times_ps,
                                                      completed_request_ids_by_node,
                                                      request.enable_execution_replay);
                    if (!host_result.resource_semantic_report.result.succeeded()) {
                        continue;
                    }

                    const auto derived_pressure_windows = build_runtime_kv_pressure_windows(
                        host_result.resource_semantic_report.feedback, resource_request.s2_trace,
                        runtime_source_trace);
                    const auto derived_network_pressure_windows =
                        build_runtime_network_pressure_windows(
                            host_result.resource_semantic_report.fabric_timeline);
                    const auto derived_completion_constraints =
                        build_runtime_batch_completion_constraints(
                            host_result.resource_semantic_report.runtime_triggers,
                            resource_request.s2_trace, resource_node_release_times_ps);
                    if (same_pressure_windows(pressure_windows, derived_pressure_windows) &&
                        same_network_pressure_windows(network_pressure_windows,
                                                      derived_network_pressure_windows) &&
                        same_completion_constraints(completion_constraints,
                                                    derived_completion_constraints)) {
                        feedback_converged = true;
                        break;
                    }
                }
                if (host_result.resource_semantic_report.result.succeeded() && !feedback_converged) {
                    throw std::runtime_error(
                        "S7 runtime/resource feedback failed to converge on the global timeline");
                }
                if (feedback_converged) {
                    host_result.resource_semantic_report = execute_s2_resource_semantics(
                        resource_request, resource_node_release_times_ps,
                        completed_request_ids_by_node, true);
                }
                if (rebuilt_from_pressure) {
                    maybe_log(
                        "S7 host rebuilt runtime admission and batching from S3 KV pressure feedback");
                }
                if (rebuilt_from_completion) {
                    maybe_log("S7 host rebuilt runtime admission and batching from resource completion "
                              "feedback");
                }
                if (rebuilt_from_network_pressure) {
                    maybe_log(
                        "S7 host rebuilt runtime batching from network queue/congestion feedback");
                }
            }
            if (!host_result.resource_semantic_report.result.succeeded()) {
                const auto &error = host_result.resource_semantic_report.result.errors.front();
                const bool route_unavailable =
                    error.code == "RESOURCE_FABRIC_EXECUTION_FAILED" &&
                    (error.field_path.find("route_unavailable") != std::string::npos ||
                     error.message.find("route_unavailable") != std::string::npos);
                if (!route_unavailable) {
                    throw std::runtime_error(
                        "S7 resource-semantic execution failed: " + error.code + ": " +
                        error.message +
                        (error.field_path.empty() ? "" : " [" + error.field_path + "]"));
                }
                // A disconnected topology is a valid fail-closed simulation
                // outcome.  Keep its route_unavailable evidence and empty/zero
                // transfer result so the host can expose a partial run without
                // manufacturing latency or transport completion.
                maybe_log("S7 host retained route_unavailable as an explicit partial outcome");
            }
            maybe_log(
                "S7 host closed S3/S4/S5 resource semantics on the S6 completion boundary");
            if (use_s7_resource_fabric) {
                host_result.execution_result.has_authoritative_resource_timeline = true;
                auto &primary_fabric_report = host_result.execution_result.fabric_report;
                primary_fabric_report.timeline = host_result.resource_semantic_report.fabric_timeline;
                primary_fabric_report.module_stats =
                    host_result.resource_semantic_report.fabric_module_stats;
                primary_fabric_report.fallback_reasons =
                    host_result.resource_semantic_report.fabric_fallback_reasons;
                primary_fabric_report.hotspots = host_result.resource_semantic_report.fabric_hotspots;
                primary_fabric_report.end_to_end_latency_us =
                    static_cast<double>(host_result.resource_semantic_report.completion_time_ps) / 1e6;
                if (host_result.execution_result.has_runtime_event_trace &&
                    host_result.resource_semantic_report.result.succeeded()) {
                    apply_resource_completion_triggers(
                        host_result.execution_result.runtime_event_trace,
                        resource_request.s2_trace,
                        host_result.resource_semantic_report.runtime_triggers,
                        host_result.resource_semantic_report.feedback);
                    layer_detail::refresh_runtime_feedback(
                        request.execution_request, host_result.execution_result, &primary_fabric_report);
                }
                maybe_log(
                    "S7 host promoted resource-semantic fabric execution to the primary timeline");
            }
        }

        // Enrich the final aggregate timeline, including resource/network feedback.
        // Membership comes from the actual execution nodes, not an invented model call.
        if (has_runtime_source_trace && host_result.execution_result.has_runtime_event_trace) {
            std::map<std::string, std::string> groups;
            bool any_group = false;
            for (const auto& source : runtime_source_trace.requests) {
                const auto [it, inserted] = groups.emplace(source.request_id, source.business_group_id);
                if (!inserted && it->second != source.business_group_id)
                    throw std::runtime_error("RUNTIME_REQUEST_GROUP_CONFLICT");
                any_group = any_group || !source.business_group_id.empty();
            }
            if (any_group) {
                std::map<std::string, std::vector<std::string>> members_by_node;
                for (const auto& node : resource_request.s2_trace.nodes) {
                    auto& members = members_by_node[node.node_id];
                    for (const auto& collective : node.collectives)
                        if (std::find(members.begin(), members.end(), collective.request_id) == members.end())
                            members.push_back(collective.request_id);
                }
                for (auto& event : host_result.execution_result.runtime_event_trace.events) {
                    if (event.kind == RuntimeEventKind::BatchIssue) {
                        const auto members = members_by_node.find(event.batch_id);
                        if (members == members_by_node.end() || members->second.empty())
                            throw std::runtime_error("RUNTIME_BATCH_GROUP_MEMBERS_MISSING");
                        event.batch_request_ids = members->second;
                    }
                    const auto attach = [&](const std::string& id) {
                        const auto group = groups.find(id);
                        if (group == groups.end())
                            throw std::runtime_error("RUNTIME_GROUP_REQUEST_UNKNOWN");
                        if (!group->second.empty())
                            event.request_business_groups[id] = group->second;
                    };
                    if (!event.request_id.empty()) attach(event.request_id);
                    for (const auto& id : event.batch_request_ids) attach(id);
                }
                host_result.execution_result.runtime_event_summary =
                    summarize(host_result.execution_result.runtime_event_trace);
                host_result.execution_result.runtime_request_summaries =
                    summarize_by_request(host_result.execution_result.runtime_event_trace);
            }
        }

    } // legacy fixture path

    if (host_result.dense_snapshot && host_result.resource_semantic_report.des_termination=="boundary_reached") return host_result;

    if (host_result.execution_result.has_runtime_event_trace) {
        maybe_log("S7 host observed runtime event trace for downstream S8/S9 consumers");
    }
    const std::string metric_scope =
        to_string(request.execution_request.range.from_subsystem) + "->" +
        to_string(request.execution_request.range.to_subsystem);
    if (host_result.execution_result.has_runtime_event_trace) {
        const SystemMetricsInput system_metrics =
            layer_detail::build_system_metrics_input_for_host(
                host_result.execution_result.fabric_report,
                host_result.execution_result.runtime_request_summaries,
                !request.request_metrics_only);
        host_result.metrics_report = build_metrics_report(
            host_result.execution_result.runtime_event_trace,
            host_result.execution_result.runtime_event_summary,
            host_result.execution_result.runtime_request_summaries,
            request.execution_request.trace_provenance,
            metric_scope,
            !host_result.execution_result.fabric_report.timeline.empty(),
            host_result.execution_result.has_resource_convergence_report
                ? &host_result.execution_result.resource_convergence_report
                : nullptr,
            &system_metrics,
            host_result.has_resource_semantic_report && !request.request_metrics_only
                ? &host_result.resource_semantic_report.operations
                : nullptr);
        if (request.request_metrics_only)
            host_result.metrics_report.boundary_notes.push_back(
                "Request timing only: per-request resource and network phase attribution was omitted.");
        if (host_result.has_resource_semantic_report)
            attach_device_metrics(host_result.metrics_report.system_metrics,
                                  request.execution_request.topology,
                                  host_result.resource_semantic_report.operations,
                                  host_result.metrics_report.observation_start_time_ps,
                                  host_result.metrics_report.observation_end_time_ps);
        host_result.has_metrics_report = true;
        maybe_log("S7 host attached MetricsReport");
    } else if (request.execution_request.range.from_subsystem == SubsystemId::S3) {
        host_result.metrics_report = build_resource_boundary_metrics_report(
            request.execution_request.s3_trace,
            request.execution_request.trace_provenance,
            metric_scope);
        host_result.has_metrics_report = true;
        maybe_log("S7 host attached resource-boundary MetricsReport");
    } else if (request.execution_request.range.from_subsystem == SubsystemId::S4) {
        host_result.metrics_report = build_resource_boundary_metrics_report(
            request.execution_request.s4_trace,
            request.execution_request.trace_provenance,
            metric_scope);
        host_result.has_metrics_report = true;
        maybe_log("S7 host attached resource-boundary MetricsReport");
    }
    if (host_result.has_metrics_report &&
        request.execution_request.range.to_subsystem != SubsystemId::S6) {
        // Upstream fixture progress is not a full request completion prediction.
        auto &metrics = host_result.metrics_report;
        metrics.completed_request_count = 0;
        metrics.throughput_requests_per_second = 0;
        metrics.ttft_distribution = {};
        metrics.tpot_distribution = {};
        metrics.end_to_end_latency_distribution = {};
        metrics.percentile_subjects.clear();
        for (auto &record : metrics.request_metrics) {
            if (record.status == "completed") record.status = "incomplete";
            record.has_first_token_time = false;
            record.has_ttft_sample = false;
            record.has_tpot_sample = false;
            record.has_end_to_end_latency_sample = false;
            record.first_token_time_ps = record.completion_time_ps = 0;
            record.ttft_ps = record.tpot_ps = record.end_to_end_latency_ps = 0;
        }
        metrics.claim_scope_summary =
            "Boundary stops before downstream device/network completion; request E2E, TTFT, "
            "TPOT and throughput are unavailable, not zero-valued predictions.";
        metrics.boundary_notes.push_back(metrics.claim_scope_summary);
    }
    if (request.enable_request_attribution) {
        host_result.request_attribution_reports = build_dense_request_attributions(
            host_result, request.execution_request.trace_provenance);
    }
    if (!request.enable_tail_attribution) {
        maybe_log("S7 host suppressed tail attribution by request");
    } else if (dense_mode && request.execution_request.range.to_subsystem == SubsystemId::S6) {
        host_result.tail_cause_chain_report = build_dense_tail_attribution(host_result, request.execution_request.trace_provenance);
        host_result.has_tail_cause_chain_report = true;
    } else if (!dense_mode && host_result.execution_result.has_runtime_event_trace) {
        host_result.tail_cause_chain_report = build_tail_cause_chain_report(
            host_result.execution_result.runtime_event_trace,
            host_result.execution_result.runtime_event_summary,
            host_result.execution_result.runtime_request_summaries,
            host_result.execution_result.has_resource_convergence_report
                ? &host_result.execution_result.resource_convergence_report
                : nullptr,
            host_result.has_metrics_report ? &host_result.metrics_report : nullptr);
        host_result.tail_cause_chain_report.trace_provenance =
            request.execution_request.trace_provenance;
        S9::apply_tail_attribution_audit(host_result.tail_cause_chain_report);
        host_result.has_tail_cause_chain_report = true;
        maybe_log("S7 host attached TailCauseChainReport");
    }
    host_result.execution_envelope = build_execution_envelope(
        request,
        host_result.execution_result,
        host_result.has_tail_cause_chain_report,
        host_result.has_tail_cause_chain_report ? &host_result.tail_cause_chain_report : nullptr);
    if (!request.execution_request.execution_partition_program.empty()) {
        // Submission carries partition provenance; asynchronous completion carries
        // final resource state. Export one merged final record per operation.
        std::map<std::string, ResourceOperationRecord> final_operations;
        for (const auto& op : host_result.resource_semantic_report.operations) {
            auto merged = op;
            const auto previous = final_operations.find(op.contract.operation_id);
            if (previous != final_operations.end())
                for (const auto& attribute : previous->second.attributes)
                    merged.attributes.emplace(attribute);
            final_operations[op.contract.operation_id] = std::move(merged);
        }
        for (const auto& [id, op] : final_operations) {
            (void)id;
            if (op.attributes.count("partition_source_id") && !op.attributes.at("partition_source_id").empty()) {
                if (op.state != "completed" || op.completion_time_ps < op.start_time_ps)
                    throw std::runtime_error("PARTITION_EXECUTION_EVIDENCE_INCOMPLETE");
                host_result.execution_envelope.partition_operations.push_back(op);
            }
        }
    }
    host_result.validation_report = layer_detail::build_validation_report(
        request,
        host_result.execution_envelope,
        host_result.execution_result,
        host_result.has_tail_cause_chain_report,
        host_result.has_tail_cause_chain_report ? &host_result.tail_cause_chain_report : nullptr);
    if (host_result.has_metrics_report &&
        host_result.validation_report.validation_lane == "held_out_real_trace" &&
        host_result.validation_report.evidence_tier != "held_out_validation") {
        host_result.metrics_report.evidence_tier = host_result.validation_report.evidence_tier;
        host_result.metrics_report.claim_scope_summary =
            "Request-level metrics are derived from real-trace runtime evidence within " +
            metric_scope +
            ", but the held-out baseline does not match the current authoritative timeline; "
            "use these metrics only as bounded real-trace evidence until recalibration.";
        host_result.metrics_report.boundary_notes.push_back(
            "Held-out validation gates are incomplete; metric evidence cannot exceed the "
            "validation evidence tier.");
    }
    if (dense_mode) {
        const std::string scope = "Uncalibrated analytical model prediction on global DES; scope limited to model consistency and exploration.";
        host_result.metrics_report.metric_lane = "model_consistency";
        host_result.metrics_report.evidence_tier = "uncalibrated_model_prediction";
        host_result.metrics_report.claim_scope_summary = scope;
        host_result.metrics_report.boundary_notes.push_back("dense_execution=" + dense_execution_profile_json(dense_trace.dense_execution));
        host_result.metrics_report.boundary_notes.push_back("Homogeneous TP representative rank; batch operations shared by all requests; no measured CPU/driver costs or calibrated overlap.");
        host_result.validation_report.evidence_tier = "uncalibrated_model_prediction";
        host_result.validation_report.validation_lane = "model_consistency";
        host_result.validation_report.claim_scope_summary = scope;
        host_result.validation_report.open_gaps.push_back("Device/link/runtime calibration and held-out validation pending; critical-path attribution remains a model explanation.");
        host_result.execution_envelope.notes.push_back(scope);
    } else if (host_result.execution_result.has_runtime_event_trace) {
        host_result.metrics_report.boundary_notes.push_back("Legacy communication fixture: model_id is a label; full model compute and physical model KV are not inferred. Do not use these timings as model-performance predictions.");
        host_result.execution_envelope.notes.push_back("Legacy runtime/communication fixture; no model-specific performance closure.");
    }
    maybe_log("S7 host emitted execution envelope");
    maybe_log("S7 host attached ValidationReport");
    return host_result;
}

} // namespace TileSim::Core
