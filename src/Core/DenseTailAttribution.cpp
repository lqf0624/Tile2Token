#include "Core/DenseModelExecution.h"
#include "Core/LayerAdapters.h"
#include "Core/NetworkWaitAttribution.h"
#include "S9_Metrics/EvidenceContracts.h"
#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>

namespace TileSim::Core {
namespace {
using Event = SimulationEventContract;
struct AttributionIndex {
    std::map<std::string, const Event *> events, submitted, calls_completed, first_submissions;
    std::map<std::string, const Event *> host_dispatch_completed;
    std::map<std::string, const ResourceOperationRecord *> completed_operations;
    std::map<std::string, std::vector<const S1RuntimeEvent *>> dispatches;
    std::map<std::string, std::map<std::string, const Event *>> controls;
    std::map<std::pair<std::string, uint64_t>, std::vector<const Event *>> handoffs;
    std::map<std::string, std::vector<const ResourceOperationRecord *>> publications;
    NetworkWaitAttributor network;
    explicit AttributionIndex(const S7HostResult &host) : network(host.resource_semantic_report) {
        for (const auto &record : host.resource_semantic_report.des_committed_events) {
            const auto &e = record.event;
            events.emplace(e.event_id, &e);
            if (e.event_kind == "stage_submit")
                submitted.emplace(e.subject_id, &e);
            if (e.event_kind == "runtime_dispatch_complete")
                host_dispatch_completed.emplace(e.subject_id, &e);
            if (e.event_kind == "call_complete" || e.event_kind == "handoff_complete" ||
                e.event_kind == "swap_complete")
                calls_completed.emplace(e.subject_id, &e);
            if (e.event_kind == "prefix_ready" || e.event_kind == "runtime_resume")
                controls[e.subject_id].emplace(e.event_id, &e);
        }
        for (const auto &op : host.resource_semantic_report.operations)
            if (op.state == "completed")
                completed_operations[op.contract.fragment_id] = &op;
        // Submission records retain the call identity even when an asynchronous
        // completion record carries only resource-specific attributes.
        for (const auto &op : host.resource_semantic_report.operations) {
            const auto submitted_event = submitted.find(op.contract.fragment_id);
            const auto call = op.attributes.find("model_execution_call_id");
            if (submitted_event == submitted.end() || call == op.attributes.end())
                continue;
            const auto *start = submitted_event->second;
            auto [it, inserted] = first_submissions.emplace(call->second, start);
            if (!inserted && (start->event_time_ps < it->second->event_time_ps ||
                              (start->event_time_ps == it->second->event_time_ps &&
                               start->event_id < it->second->event_id)))
                it->second = start;
        }
        for (const auto &op : host.resource_semantic_report.operations)
            if (op.contract.resource_kind == "kv_cache" && op.operation_kind == "publish" &&
                op.attributes.count("committed_control_event_id"))
                publications[op.attributes.at("committed_control_event_id")].push_back(&op);
        for (const auto &[id, end] : calls_completed) {
            (void)id;
            if ((end->event_kind != "handoff_complete" && end->event_kind != "swap_complete") ||
                end->dependency_event_ids.size() != 1)
                continue;
            const auto *finish = events.at(end->dependency_event_ids.front());
            const auto *op = completed_operations.at(finish->subject_id);
            handoffs[{op->attributes.at("request_id"), end->event_time_ps}].push_back(end);
        }
        for (const auto &e : host.execution_result.runtime_event_trace.events) {
            if (e.kind == RuntimeEventKind::BatchIssue)
                for (const auto &id : e.batch_request_ids)
                    dispatches[id].push_back(&e);
            else if (e.kind == RuntimeEventKind::KVHandoffReady ||
                     e.kind == RuntimeEventKind::KVSwapReady)
                dispatches[e.request_id].push_back(&e);
        }
        // The rank controller commits one resume for the whole TP group.
        // Individual request chains must still prove their last call was its parent.
        for (const auto &[id, event] : events) {
            if (event->event_kind != "runtime_resume" || event->dependency_event_ids.size() != 1 ||
                events.at(event->dependency_event_ids.front())->event_kind != "rank_takeover_attempt")
                continue;
            for (const auto &entry : dispatches)
                controls[entry.first].emplace(id, event);
        }
    }
};
TailCauseChainReport build_request(const S7HostResult &host, const TraceProvenance &provenance,
                                   const RequestMetricsRecord *selected,
                                   const AttributionIndex &index) {
    const auto &events = index.events;
    const auto &submitted = index.submitted;
    const auto &calls_completed = index.calls_completed;
    const auto &completed_operations = index.completed_operations;
    const auto &network = index.network;
    const std::map<std::string, const Event *> empty_controls;
    const auto found_controls = index.controls.find(selected->request_id);
    const auto &controls =
        found_controls == index.controls.end() ? empty_controls : found_controls->second;
    TailCauseChainReport report;
    report.trace_name = host.execution_result.runtime_event_trace.trace_name;
    report.report_id = report.trace_name + "::dense_request_critical_path";
    report.trace_provenance = provenance;
    report.symptom = "maximum_modeled_request_latency";
    report.explained_entity_kind = "request";
    report.explained_entity_id = selected->request_id;
    report.observation_start_time_ps = selected->arrival_time_ps;
    report.observation_end_time_ps = selected->completion_time_ps;
    report.metric_evidence_links = {"RequestMetricsRecord:" + selected->request_id};
    report.validation_links = {"DESCommittedEvents:" +
                               host.resource_semantic_report.des_committed_event_digest};
    // Functional temporal coverage is distinct from hardware calibration confidence.
    report.confidence = 0;
    report.unresolved_gaps = {
        "Uncalibrated model critical-path explanation; no real-system causal or timing validation.",
        "Shared batch wall time is experienced by each member, not an additive resource-cost "
        "allocation.",
        "Network subintervals partition one committed critical branch, not aggregate link cost "
        "or a counterfactual congestion attribution."};
    uint64_t cursor = selected->arrival_time_ps;
    std::map<std::pair<SubsystemId, std::string>, uint64_t> totals;
    const auto append = [&](SubsystemId module, const std::string &code, uint64_t begin,
                            uint64_t end, const std::string &evidence) {
        if (begin != cursor || end < begin)
            throw std::runtime_error("DENSE_ATTRIBUTION_TIME_GAP");
        if (end > begin) {
            TailCauseChainLink link;
            link.cause_id = "critical_interval_" + std::to_string(report.cause_chain.size());
            link.subsystem = module;
            link.cause_code = code;
            link.title = code;
            link.evidence = evidence;
            link.start_time_ps = begin;
            link.end_time_ps = end;
            report.cause_chain.push_back(std::move(link));
            totals[{module, code}] += end - begin;
            report.resource_evidence_links.push_back(evidence);
        }
        cursor = end;
    };
    const auto attach_network = [&](const Event *start, const Event *finish) {
        if (report.cause_chain.empty() || start->event_time_ps == finish->event_time_ps)
            return;
        auto &parent = report.cause_chain.back();
        for (auto interval : network.explain(start->event_id, finish->event_id)) {
            interval.start_time_ps = std::max(interval.start_time_ps, parent.start_time_ps);
            interval.end_time_ps = std::min(interval.end_time_ps, parent.end_time_ps);
            if (interval.start_time_ps >= interval.end_time_ps)
                continue;
            report.resource_evidence_links.push_back(interval.evidence);
            if (!interval.unresolved_reason.empty())
                report.unresolved_gaps.push_back("Network demand " + interval.demand_id + ": " +
                                                 interval.unresolved_reason);
            parent.network_intervals.push_back(std::move(interval));
        }
    };
    const Event *previous_call_end = nullptr;
    for (const auto *entry : index.dispatches.at(selected->request_id)) {
        const auto &dispatch = *entry;
        const Event *call_end = nullptr;
        uint64_t dispatch_time = dispatch.event_time_ps;
        std::string call_id = dispatch.model_execution_call_id;
        if ((dispatch.kind == RuntimeEventKind::KVHandoffReady ||
             dispatch.kind == RuntimeEventKind::KVSwapReady) &&
            dispatch.request_id == selected->request_id) {
            const auto found = index.handoffs.find({selected->request_id, dispatch.event_time_ps});
            if (found == index.handoffs.end())
                throw std::runtime_error("DENSE_ATTRIBUTION_HANDOFF_EVIDENCE_REQUIRED");
            if (found->second.size() != 1)
                throw std::runtime_error("DENSE_ATTRIBUTION_HANDOFF_AMBIGUOUS");
            call_end = found->second.front();
            call_id = call_end->subject_id;
            const auto *finish = events.at(call_end->dependency_event_ids.front());
            dispatch_time = submitted.at(finish->subject_id)->event_time_ps;
        } else if (dispatch.kind == RuntimeEventKind::BatchIssue &&
                   std::find(dispatch.batch_request_ids.begin(), dispatch.batch_request_ids.end(),
                             selected->request_id) != dispatch.batch_request_ids.end()) {
            call_end = calls_completed.at(call_id);
        } else {
            continue;
        }
        for (const auto &[event_id, ready] : controls) {
            if (ready->event_kind != "prefix_ready" || ready->subject_id != selected->request_id ||
                ready->event_time_ps <= cursor || ready->event_time_ps > dispatch_time)
                continue;
            if (ready->dependency_event_ids.size() != 1)
                throw std::runtime_error("PREFIX_ATTRIBUTION_SOURCE_REQUIRED");
            const auto *source = events.at(ready->dependency_event_ids.front());
            if (source->event_kind != "call_complete")
                throw std::runtime_error("PREFIX_ATTRIBUTION_SOURCE_CALL_REQUIRED");
            const auto published = index.publications.find(source->event_id);
            if (published == index.publications.end())
                throw std::runtime_error("PREFIX_ATTRIBUTION_PUBLISH_REQUIRED");
            for (const auto *op : published->second)
                report.resource_evidence_links.push_back("ResourceOperation:" +
                                                         op->contract.operation_id);
            append(SubsystemId::S3, "prefix_data_readiness_wait", cursor, ready->event_time_ps,
                   "DESCommittedEvent:" + event_id);
            report.resource_evidence_links.push_back("DESCommittedEvent:" + source->event_id);
        }
        for (const auto &[event_id, resumed] : controls) {
            if (resumed->event_kind != "runtime_resume" ||
                resumed->event_time_ps <= cursor ||
                resumed->event_time_ps > dispatch_time)
                continue;
            const bool peer = resumed->subject_id != selected->request_id;
            if (peer && (!previous_call_end || resumed->dependency_event_ids.size() != 1 ||
                         events.at(resumed->dependency_event_ids.front())->event_kind != "rank_takeover_attempt"))
                continue;
            const Event *trigger = resumed;
            for (size_t depth = 0; depth <= 257; ++depth) {
                if (trigger->dependency_event_ids.size() != 1)
                    throw std::runtime_error("RUNTIME_PREEMPTION_CAUSE_REQUIRED");
                trigger = events.at(trigger->dependency_event_ids.front());
                if (trigger->event_kind != "rank_takeover_attempt" &&
                    trigger->event_kind != "rank_loss_detected")
                    break;
                if (trigger->subject_id != resumed->subject_id)
                    throw std::runtime_error("RANK_FAILOVER_IDENTITY_MISMATCH");
                report.resource_evidence_links.push_back("DESCommittedEvent:" + trigger->event_id);
            }
            if ((peer && trigger != previous_call_end) ||
                trigger->event_kind != "call_complete" || trigger->event_time_ps != cursor)
                throw std::runtime_error("RUNTIME_PREEMPTION_CAUSE_REQUIRED");
            append(SubsystemId::S1, "runtime_preemption_wait", cursor, resumed->event_time_ps,
                   "DESCommittedEvent:" + event_id);
        }
        const auto *dispatch_boundary = index.first_submissions.at(call_id);
        const auto waits_for_host = [&](const Event &start) {
            const auto &op = *completed_operations.at(start.subject_id);
            const auto ready = op.attributes.find("runtime_submission_ready_time_ps");
            return ready != op.attributes.end() &&
                   std::stoull(ready->second) == start.event_time_ps;
        };
        const auto host_dispatch = index.host_dispatch_completed.find(call_id);
        if (host_dispatch == index.host_dispatch_completed.end() &&
            dispatch_boundary->event_time_ps != dispatch_time &&
            !(dispatch_boundary->event_time_ps > dispatch_time && waits_for_host(*dispatch_boundary)))
            throw std::runtime_error("DENSE_ATTRIBUTION_DISPATCH_BOUNDARY_MISMATCH");
        append(SubsystemId::S1, "runtime_wait_for_dispatch", cursor, dispatch_time,
               "DESCommittedEvent:" + dispatch_boundary->event_id);
        if (call_end->dependency_event_ids.size() != 1)
            throw std::runtime_error("DENSE_ATTRIBUTION_CALL_PARENT");
        const Event *stage = events.at(call_end->dependency_event_ids.front());
        const Event *runtime_service = nullptr;
        if (stage->event_kind == "runtime_service_complete") {
            runtime_service = stage;
            if (stage->subject_id != call_id || stage->dependency_event_ids.size() != 1 ||
                stage->event_time_ps != call_end->event_time_ps)
                throw std::runtime_error("DENSE_ATTRIBUTION_RUNTIME_SERVICE_INVALID");
            stage = events.at(stage->dependency_event_ids.front());
        }
        std::vector<const Event *> critical_stages;
        std::set<std::string> seen;
        while (stage->event_kind == "stage_complete") {
            if (!seen.insert(stage->subject_id).second)
                throw std::runtime_error("DENSE_ATTRIBUTION_DEPENDENCY_CYCLE");
            critical_stages.push_back(stage);
            const auto *start = submitted.at(stage->subject_id);
            if (start->dependency_event_ids.size() != 1)
                throw std::runtime_error("DENSE_ATTRIBUTION_STAGE_PARENT");
            stage = events.at(start->dependency_event_ids.front());
            if (stage->event_kind == "buffer_grant") {
                if (stage->dependency_event_ids.empty())
                    throw std::runtime_error("BUFFER_ATTRIBUTION_READY_REQUIRED");
                stage = events.at(stage->dependency_event_ids.front());
                if (stage->event_kind != "stage_ready" || stage->dependency_event_ids.size() != 1)
                    throw std::runtime_error("BUFFER_ATTRIBUTION_READY_REQUIRED");
                stage = events.at(stage->dependency_event_ids.front());
            }
        }
        // The ready transition names the last dependency to complete. Following
        // these committed edges selects one deterministic critical branch at ties.
        if (host_dispatch != index.host_dispatch_completed.end()) {
            if (stage != host_dispatch->second || stage->event_time_ps > dispatch_boundary->event_time_ps)
                throw std::runtime_error("DENSE_ATTRIBUTION_HOST_DISPATCH_DEPENDENCY");
            append(SubsystemId::S1, "runtime_dispatch_service_and_queue", cursor, stage->event_time_ps,
                   "DESCommittedEvent:" + stage->event_id);
        }
        std::reverse(critical_stages.begin(), critical_stages.end());
        for (const auto *finish : critical_stages) {
            const auto *start = submitted.at(finish->subject_id);
            const auto *op = completed_operations.at(finish->subject_id);
            const auto *parent = events.at(start->dependency_event_ids.front());
            if (parent->event_kind == "buffer_grant") {
                const auto *ready = events.at(parent->dependency_event_ids.front());
                if (ready->event_time_ps != cursor || start->event_time_ps != parent->event_time_ps)
                    throw std::runtime_error("BUFFER_ATTRIBUTION_TIME_MISMATCH");
                append(SubsystemId::S2, "execution_buffer_wait", cursor, start->event_time_ps,
                       "DESCommittedEvent:" + parent->event_id);
                for (const auto &dependency : parent->dependency_event_ids)
                    report.resource_evidence_links.push_back("DESCommittedEvent:" + dependency);
            }
            if (start->event_time_ps > cursor && waits_for_host(*start))
                append(SubsystemId::S1, "runtime_device_submission_wait", cursor, start->event_time_ps,
                       "DESCommittedEvent:" + start->event_id);
            if (start->event_time_ps != cursor || op->completion_time_ps != finish->event_time_ps)
                throw std::runtime_error(
                    "DENSE_ATTRIBUTION_OPERATION_TIME_MISMATCH: " + op->contract.operation_id +
                    " submit=" + std::to_string(start->event_time_ps) +
                    " previous=" + std::to_string(cursor) +
                    " resource_completion=" + std::to_string(op->completion_time_ps) +
                    " committed_completion=" + std::to_string(finish->event_time_ps));
            const bool pd_reservation = call_end->event_kind == "handoff_complete" &&
                op->contract.resource_kind == "kv_cache" && op->operation_kind == "allocate" &&
                start->event_time_ps == finish->event_time_ps;
            if (pd_reservation) {
                // A copy handoff reserves destination pages before transmitting.
                // This zero-service transition is causal evidence, not a network wait.
                append(SubsystemId::S3, "kv_destination_reservation", cursor, finish->event_time_ps,
                       "DESCommittedEvent:" + finish->event_id);
            } else if (call_end->event_kind == "handoff_complete" ||
                call_end->event_kind == "swap_complete") {
                if (finish->dependency_event_ids.size() != 1 ||
                    events.at(finish->dependency_event_ids.front())->event_kind !=
                        "network_complete")
                    throw std::runtime_error("DENSE_ATTRIBUTION_HANDOFF_NETWORK_REQUIRED");
                append(SubsystemId::S6,
                       call_end->event_kind == "swap_complete" ? "kv_swap_network_wait"
                                                               : "kv_handoff_network_wait",
                       cursor, finish->event_time_ps,
                       "DESCommittedEvent:" + finish->dependency_event_ids.front());
                attach_network(start, finish);
                report.resource_evidence_links.push_back("ResourceOperation:" +
                                                         op->contract.operation_id);
                continue;
            }
            const auto &kind = op->contract.resource_kind;
            const auto module = kind == "device"     ? SubsystemId::S4
                                : kind == "kv_cache" ? SubsystemId::S3
                                                     : SubsystemId::S5;
            const auto evidence = "ResourceOperation:" + op->contract.operation_id;
            append(module, kind + "_resource_wait", cursor, op->start_time_ps, evidence);
            append(module, kind == "collective" ? "collective_network_wait" : kind + "_service",
                   cursor, finish->event_time_ps, evidence);
            if (kind == "collective" && op->start_time_ps < finish->event_time_ps)
                attach_network(start, finish);
            if(kind=="collective")for(const auto& flow:host.resource_semantic_report.fabric_timeline)
                if(flow.collective_id==op->contract.operation_id&&flow.resource_annotations.count("native_wait_link_observed"))
                    report.resource_evidence_links.push_back("NativeWaitLinks:"+flow.phase_id+"; non-additive to selected committed request branch");
        }
        if (runtime_service)
            append(SubsystemId::S1, "runtime_iteration_service", cursor,
                   runtime_service->event_time_ps,
                   "DESCommittedEvent:" + runtime_service->event_id);
        previous_call_end = call_end;
        if (cursor != call_end->event_time_ps)
            throw std::runtime_error("DENSE_ATTRIBUTION_CALL_TIME_MISMATCH");
    }
    if (cursor != selected->completion_time_ps || cursor <= selected->arrival_time_ps)
        throw std::runtime_error("DENSE_ATTRIBUTION_REQUEST_TIME_MISMATCH");
    for (const auto &[key, duration] : totals) {
        const auto &[module, code] = key;
        const std::string detail = "Non-overlapping modeled critical-path duration; shared batch "
                                   "time is not divided among members.";
        report.contributing_factors.push_back(
            {module, code, detail, static_cast<double>(duration)});
        TailAttributionRankRecord row;
        row.subsystem = module;
        row.component_code = code;
        row.detail = detail;
        row.score_ps = static_cast<double>(duration);
        row.share = row.score_ps / static_cast<double>(selected->end_to_end_latency_ps);
        row.evidence_link = report.validation_links.front();
        report.attribution_ranking.push_back(std::move(row));
    }
    std::sort(report.attribution_ranking.begin(), report.attribution_ranking.end(),
              [](const auto &a, const auto &b) {
                  return a.score_ps > b.score_ps ||
                         (a.score_ps == b.score_ps && a.component_code < b.component_code);
              });
    for (size_t i = 0; i < report.attribution_ranking.size(); ++i) {
        report.attribution_ranking[i].rank = i + 1;
        report.attribution_ranking[i].attribution_id = "dense_critical_" + std::to_string(i);
    }
    report.completeness = 1;
    S9::apply_tail_attribution_audit(report);
    if (!report.attribution_conserved)
        throw std::runtime_error("DENSE_ATTRIBUTION_NOT_CONSERVED");
    return report;
}
} // namespace
std::vector<TailCauseChainReport>
build_dense_request_attributions(const S7HostResult &host, const TraceProvenance &provenance) {
    if (!host.execution_result.has_dense_resource_evidence ||
        host.metrics_report.request_metrics.empty())
        throw std::runtime_error("DENSE_ATTRIBUTION_EVIDENCE_REQUIRED");
    AttributionIndex index(host);
    std::vector<TailCauseChainReport> reports;
    std::set<std::string> identities;
    for (const auto &metric : host.metrics_report.request_metrics) {
        if (!identities.insert(metric.request_id).second)
            throw std::runtime_error("DENSE_ATTRIBUTION_REQUEST_DUPLICATED");
        auto report = build_request(host, provenance, &metric, index);
        report.report_id = report.trace_name + "::request_critical_path::" + metric.request_id;
        report.symptom = "modeled_request_latency";
        for (size_t i = 0; i < report.cause_chain.size(); ++i)
            report.cause_chain[i].cause_id = report.report_id + "::cause::" + std::to_string(i);
        for (auto &rank : report.attribution_ranking)
            rank.attribution_id = report.report_id + "::attribution::" + to_string(rank.subsystem) +
                                  "::" + rank.component_code;
        reports.push_back(std::move(report));
    }
    return reports;
}
TailCauseChainReport build_dense_tail_attribution(const S7HostResult &host,
                                                  const TraceProvenance &provenance) {
    const auto &metrics = host.metrics_report.request_metrics;
    if (!host.execution_result.has_dense_resource_evidence || metrics.empty())
        throw std::runtime_error("DENSE_ATTRIBUTION_EVIDENCE_REQUIRED");
    const auto selected =
        std::max_element(metrics.begin(), metrics.end(), [](const auto &a, const auto &b) {
            return a.end_to_end_latency_ps < b.end_to_end_latency_ps ||
                   (a.end_to_end_latency_ps == b.end_to_end_latency_ps &&
                    a.request_id > b.request_id);
        });
    return build_request(host, provenance, &*selected, AttributionIndex(host));
}
} // namespace TileSim::Core
