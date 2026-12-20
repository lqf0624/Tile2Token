#include "WindTunnelInternal.h"
#include "Core/TextSupport.h"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace TileSim::Core {

namespace wind_tunnel {

StructuredSubjectRef make_subject(const std::string &kind, const std::string &id) {
    StructuredSubjectRef subject;
    subject.kind = kind;
    subject.id = id;
    if (kind == "request") {
        subject.request_id = id;
    } else if (kind == "fabric_phase") {
        subject.phase_id = id;
    } else if (kind == "memory_event") {
        subject.memory_event_id = id;
    } else if (kind == "device_task") {
        subject.device_task_id = id;
    } else if (kind == "collective") {
        subject.collective_id = id;
    } else if (kind == "cause") {
        subject.cause_id = id;
    } else if (kind == "attribution") {
        subject.attribution_id = id;
    } else if (kind == "stage") {
        subject.stage_id = id;
    } else if (kind == "check") {
        subject.check_id = id;
    } else if (kind == "candidate") {
        subject.candidate_id = id;
    } else if (kind == "fabric_domain") {
        subject.fabric_domain_id = id;
    } else if (kind == "objective") {
        subject.objective_id = id;
    } else if (kind == "executed_s6_knob") {
        subject.knob_id = id;
    } else if (kind == "backend_run_instance") {
        subject.backend_run_instance_id = id;
    }
    return subject;
}

void bind_metrics_topology_domains(const std::string &run_id,
                                   const Fabric::TopologySpec &topology,
                                   MetricsReport &metrics) {
    std::map<std::string, size_t> topology_indices;
    for (size_t index = 0; index < topology.domains.size(); ++index) {
        const std::string &domain_id = topology.domains[index].domain_id;
        if (domain_id.empty() || !topology_indices.emplace(domain_id, index).second) {
            throw std::invalid_argument("F7 topology domain_id values must be nonempty and unique");
        }
    }
    std::set<std::string> metrics_domain_ids;
    for (auto &domain : metrics.system_metrics.fabric_domain_utilization) {
        if (domain.domain_id.empty() || !metrics_domain_ids.insert(domain.domain_id).second) {
            throw std::invalid_argument("F7 metrics domain_id values must be nonempty and unique");
        }
        const auto topology_index = topology_indices.find(domain.domain_id);
        if (topology_index == topology_indices.end()) {
            throw std::invalid_argument("F7 metrics topology_domain_ref would be dangling for " +
                                        domain.domain_id);
        }
        const StructuredSubjectRef subject = make_subject("fabric_domain", domain.domain_id);
        domain.subject_refs = {subject};
        domain.topology_domain_ref = make_evidence_ref(
            run_id, "input-topology", kTopologyInputSchemaVersion,
            "/topology/domains/" + std::to_string(topology_index->second), subject);
    }
}

StructuredEvidenceRef make_evidence_ref(const std::string &run_id,
                                        const std::string &artifact_id,
                                        const std::string &schema_identity,
                                        const std::string &json_pointer,
                                        const StructuredSubjectRef &subject,
                                        const std::string &availability) {
    StructuredEvidenceRef evidence;
    evidence.run_id = run_id;
    evidence.artifact_id = artifact_id;
    evidence.schema_identity = schema_identity;
    evidence.json_pointer = json_pointer;
    evidence.availability = availability;
    evidence.subject = subject;
    return evidence;
}

std::vector<DesPartitionSpec>
make_run_bound_des_partitions(const SimulationEventIngressBatch &events) {
    std::set<std::string> subject_ids;
    std::map<std::string, std::string> event_subjects;
    std::map<std::string, uint64_t> event_times;
    for (const auto &record : events.records) {
        subject_ids.insert(record.event.subject_id);
        event_subjects.emplace(record.event.event_id, record.event.subject_id);
        event_times.emplace(record.event.event_id, record.event.event_time_ps);
    }

    std::map<std::string, std::string> parents;
    for (const std::string &subject_id : subject_ids) {
        parents.emplace(subject_id, subject_id);
    }
    const auto root_of = [&parents](std::string subject_id) {
        while (parents.at(subject_id) != subject_id) {
            subject_id = parents.at(subject_id);
        }
        return subject_id;
    };
    for (const auto &record : events.records) {
        for (const std::string &dependency_id : record.event.dependency_event_ids) {
            const auto dependency_subject = event_subjects.find(dependency_id);
            const auto dependency_time = event_times.find(dependency_id);
            if (dependency_subject == event_subjects.end() || dependency_time == event_times.end() ||
                dependency_time->second != record.event.event_time_ps) {
                continue;
            }
            const std::string lhs_root = root_of(record.event.subject_id);
            const std::string rhs_root = root_of(dependency_subject->second);
            if (lhs_root != rhs_root) {
                const std::string first = std::min(lhs_root, rhs_root);
                const std::string second = std::max(lhs_root, rhs_root);
                parents[second] = first;
            }
        }
    }

    std::map<std::string, std::vector<std::string>> components;
    for (const std::string &subject_id : subject_ids) {
        components[root_of(subject_id)].push_back(subject_id);
    }
    const size_t active_partition_count =
        std::min(components.size(), kPartitionedDesMaxPartitions);
    std::vector<DesPartitionSpec> partitions(active_partition_count);
    for (size_t index = 0; index < partitions.size(); ++index) {
        partitions[index].partition_id = "s7-timeline-partition-" + std::to_string(index);
    }
    size_t component_index = 0;
    for (const auto &component : components) {
        auto &owned_subjects = partitions[component_index % active_partition_count].subject_ids;
        owned_subjects.insert(owned_subjects.end(), component.second.begin(), component.second.end());
        ++component_index;
    }

    if (partitions.size() == 1) {
        std::string idle_subject = "__tilesim_s7_idle_partition_subject__";
        while (subject_ids.count(idle_subject) != 0) {
            idle_subject.push_back('_');
        }
        partitions.push_back({"s7-timeline-partition-1", {idle_subject}});
    }
    return partitions;
}

namespace {

size_t request_metric_index(const MetricsReport &metrics, const std::string &request_id) {
    for (size_t index = 0; index < metrics.request_metrics.size(); ++index) {
        if (metrics.request_metrics[index].request_id == request_id) {
            return index;
        }
    }
    return metrics.request_metrics.size();
}

size_t dominant_phase_index(const MetricsReport &metrics, const std::string &request_id) {
    std::string phase_id;
    for (const auto &record : metrics.system_metrics.request_fabric_contributions) {
        if (record.request_id == request_id) {
            phase_id = record.dominant_phase_id;
            break;
        }
    }
    for (size_t index = 0; index < metrics.system_metrics.phase_fabric_contributions.size();
         ++index) {
        const auto &record = metrics.system_metrics.phase_fabric_contributions[index];
        if (record.request_id == request_id && record.phase_id == phase_id) {
            return index;
        }
    }
    return metrics.system_metrics.phase_fabric_contributions.size();
}

std::vector<StructuredSubjectRef>
peer_resource_subjects(const FabricPhaseContributionRecord &phase) {
    std::vector<StructuredSubjectRef> subjects;
    if (!phase.phase_id.empty()) {
        subjects.push_back(make_subject("fabric_phase", phase.phase_id));
    }
    if (!phase.memory_event_id.empty()) {
        subjects.push_back(make_subject("memory_event", phase.memory_event_id));
    }
    if (!phase.device_task_id.empty()) {
        subjects.push_back(make_subject("device_task", phase.device_task_id));
    }
    if (!phase.not_s5_collective && !phase.collective_id.empty()) {
        subjects.push_back(make_subject("collective", phase.collective_id));
    }
    return subjects;
}

} // namespace

void bind_tail_evidence(const std::string &run_id, const MetricsReport &metrics,
                        TailCauseChainReport *tail, const std::string &request_id,
                        const std::string &request_pointer,
                        const FabricPhaseContributionRecord *phase,
                        const std::string &phase_pointer) {
    const auto request_subject = make_subject("request", request_id);
    if (tail != nullptr) {
        tail->schema_version = kTailCauseChainReportSchemaVersion;
        tail->run_id = run_id;
        size_t cause_index = 0;
        for (auto &cause : tail->cause_chain) {
            cause.cause_id = tail->report_id + "::cause::" + to_string(cause.subsystem) + "::" +
                             cause.cause_code + "::interval::" + std::to_string(cause_index++);
            cause.subject_refs.clear();
            cause.evidence_refs.clear();
            if (!request_id.empty()) {
                cause.subject_refs.push_back(request_subject);
            }
            std::string pointer = request_pointer;
            if (phase != nullptr &&
                (cause.subsystem == SubsystemId::S3 || cause.subsystem == SubsystemId::S4 ||
                 cause.subsystem == SubsystemId::S5 || cause.subsystem == SubsystemId::S6)) {
                const auto peers = peer_resource_subjects(*phase);
                cause.subject_refs.insert(cause.subject_refs.end(), peers.begin(), peers.end());
                pointer = phase_pointer;
            }
            if (!pointer.empty() && !cause.subject_refs.empty()) {
                cause.evidence_refs.push_back(make_evidence_ref(
                    run_id, "metrics", metrics.schema_version, pointer, cause.subject_refs.back()));
            }
        }
        for (auto &record : tail->attribution_ranking) {
            record.attribution_id = tail->report_id + "::attribution::" +
                                    to_string(record.subsystem) + "::" + record.component_code;
            record.subject_refs.clear();
            record.evidence_refs.clear();
            if (!request_id.empty()) {
                record.subject_refs.push_back(request_subject);
            }
            std::string pointer = request_pointer;
            if (phase != nullptr &&
                (record.subsystem == SubsystemId::S3 || record.subsystem == SubsystemId::S4 ||
                 record.subsystem == SubsystemId::S5 || record.subsystem == SubsystemId::S6)) {
                const auto peers = peer_resource_subjects(*phase);
                record.subject_refs.insert(record.subject_refs.end(), peers.begin(), peers.end());
                pointer = phase_pointer;
            }
            record.subject_refs.push_back(make_subject("attribution", record.attribution_id));
            if (!pointer.empty()) {
                record.evidence_refs.push_back(make_evidence_ref(
                    run_id, "metrics", metrics.schema_version, pointer,
                    record.subject_refs.size() > 1 ? record.subject_refs[record.subject_refs.size() - 2]
                                                   : record.subject_refs.front()));
            }
        }
    }
}

namespace {

// Shared, self-contained evidence for all request reports in one exported artifact.
struct RequestAttributionEvidence {
    std::map<std::string, size_t> event_indices, operation_indices, fabric_indices, demand_indices;
    Fabric::SimulationReport fabric;
    std::vector<const NetworkDemandRecord *> demands;
    std::vector<const SimulationEventIngressRecord *> events;
    std::vector<const ResourceOperationRecord *> operations;
    explicit RequestAttributionEvidence(const S7HostResult &host) {
        const auto &resources = host.resource_semantic_report;
        fabric.scenario_name = host.execution_result.runtime_event_trace.trace_name;
        fabric.end_to_end_latency_us = static_cast<double>(resources.completion_time_ps) / 1e6;
        fabric.timeline = resources.fabric_timeline;
        fabric.module_stats = resources.fabric_module_stats;
        fabric.fallback_reasons = resources.fabric_fallback_reasons;
        fabric.hotspots = resources.fabric_hotspots;
        for (const auto &demand : resources.network_demands) {
            if (!demand_indices.emplace(demand.contract.demand_id, demands.size()).second)
                throw std::runtime_error("REQUEST_ATTRIBUTION_DEMAND_ID_DUPLICATED");
            demands.push_back(&demand);
        }
        for (size_t i = 0; i < fabric.timeline.size(); ++i)
            if (!fabric_indices.emplace(fabric.timeline[i].phase_id, i).second)
                throw std::runtime_error("REQUEST_ATTRIBUTION_FABRIC_ID_DUPLICATED");
        for (const auto &record : resources.des_committed_events) {
            if (!event_indices.emplace(record.event.event_id, events.size()).second)
                throw std::runtime_error("REQUEST_ATTRIBUTION_EVENT_ID_DUPLICATED");
            events.push_back(&record);
        }
        std::map<std::string, const ResourceOperationRecord *> completed;
        for (const auto &op : host.resource_semantic_report.operations)
            if (op.state == "completed")
                completed[op.contract.operation_id] = &op;
        for (const auto &[id, op] : completed) {
            operation_indices.emplace(id, operations.size());
            operations.push_back(op);
        }
    }
    StructuredEvidenceRef supporting_ref(const std::string &run_id,
                                         const std::string &evidence) const {
        const auto separator = evidence.find(':');
        if (separator == std::string::npos)
            throw std::runtime_error("REQUEST_ATTRIBUTION_SOURCE_ID_MISSING");
        const auto kind = evidence.substr(0, separator);
        const auto id = evidence.substr(separator + 1);
        std::string pointer, subject_kind;
        if (kind == "ResourceOperation" && operation_indices.count(id)) {
            pointer = "/evidence/resource_operations/" + std::to_string(operation_indices.at(id));
            subject_kind = "resource_operation";
        } else if (kind == "DESCommittedEvent" && event_indices.count(id)) {
            pointer = "/evidence/des_events/" + std::to_string(event_indices.at(id));
            subject_kind = "des_event";
        } else if (kind == "NetworkDemand" && demand_indices.count(id)) {
            pointer = "/evidence/network_demands/" + std::to_string(demand_indices.at(id));
            subject_kind = "network_demand";
        } else if (kind == "FabricExecutionRecord" && fabric_indices.count(id)) {
            pointer = "/evidence/fabric/timeline/" + std::to_string(fabric_indices.at(id));
            subject_kind = "fabric_phase";
        } else {
            throw std::runtime_error("REQUEST_ATTRIBUTION_SOURCE_ID_UNRESOLVED: " + evidence);
        }
        return make_evidence_ref(run_id, "request_attribution", "tilesim.request_attribution.v1",
                                 pointer, make_subject(subject_kind, id));
    }
    void bind(const std::string &run_id, TailCauseChainReport &report) const {
        const auto bind_metric = [](StructuredEvidenceRef &ref) {
            if (ref.artifact_id == "metrics") {
                ref.artifact_id = "request_attribution";
                ref.schema_identity = "tilesim.request_attribution.v1";
                ref.json_pointer = "/metrics" + ref.json_pointer;
            }
        };
        for (auto &cause : report.cause_chain) {
            for (auto &ref : cause.evidence_refs)
                bind_metric(ref);
            const auto ref = supporting_ref(run_id, cause.evidence);
            cause.subject_refs.push_back(ref.subject);
            cause.evidence_refs.push_back(ref);
            for (auto &part : cause.network_intervals) {
                part.evidence_refs.clear();
                part.evidence_refs.push_back(supporting_ref(run_id, part.evidence));
                part.evidence_refs.push_back(
                    supporting_ref(run_id, "NetworkDemand:" + part.demand_id));
            }
        }
        // Ranking totals refer to the same contributing intervals, not only to their symptom
        // metric.
        for (auto &rank : report.attribution_ranking) {
            std::set<std::string> attached;
            for (auto &ref : rank.evidence_refs) {
                bind_metric(ref);
                attached.insert(ref.json_pointer);
            }
            for (const auto &cause : report.cause_chain) {
                if (cause.subsystem != rank.subsystem || cause.cause_code != rank.component_code)
                    continue;
                const auto attach = [&](const StructuredEvidenceRef &ref) {
                    if (ref.artifact_id == "request_attribution" &&
                        attached.insert(ref.json_pointer).second) {
                        rank.evidence_refs.push_back(ref);
                        rank.subject_refs.push_back(ref.subject);
                    }
                };
                for (const auto &ref : cause.evidence_refs)
                    attach(ref);
                for (const auto &part : cause.network_intervals)
                    for (const auto &ref : part.evidence_refs)
                        attach(ref);
            }
        }
    }
    std::string json(const std::string &run_id, const std::string &digest) const {
        const auto quoted = [](const std::string &v) {
            return "\"" + escape_json_string(v) + "\"";
        };
        const auto strings = [&](const std::vector<std::string> &items) {
            std::ostringstream result;
            result << '[';
            for (size_t i = 0; i < items.size(); ++i) {
                if (i)
                    result << ',';
                result << quoted(items[i]);
            }
            result << ']';
            return result.str();
        };
        std::ostringstream out;
        out << "{\"run_id\":" << quoted(run_id)
            << ",\"des_committed_event_digest\":" << quoted(digest) << ",\"des_events\":[";
        for (size_t i = 0; i < events.size(); ++i) {
            if (i)
                out << ',';
            const auto &record = *events[i];
            const auto &event = record.event;
            out << "{\"event_id\":" << quoted(event.event_id)
                << ",\"subject_id\":" << quoted(event.subject_id)
                << ",\"event_kind\":" << quoted(event.event_kind)
                << ",\"event_time_ps\":" << event.event_time_ps
                << ",\"boundary\":" << quoted(to_string(record.boundary))
                << ",\"origin\":" << quoted(to_string(record.origin))
                << ",\"source_mode\":" << quoted(to_string(event.header.source_mode))
                << ",\"evidence_grade\":" << quoted(to_string(event.header.evidence_grade))
                << ",\"dependency_event_ids\":" << strings(event.dependency_event_ids) << '}';
        }
        out << "],\"resource_operations\":[";
        for (size_t i = 0; i < operations.size(); ++i) {
            if (i)
                out << ',';
            const auto &op = *operations[i];
            out << "{\"operation_id\":" << quoted(op.contract.operation_id)
                << ",\"fragment_id\":" << quoted(op.contract.fragment_id)
                << ",\"resource_kind\":" << quoted(op.contract.resource_kind)
                << ",\"operation_kind\":" << quoted(op.operation_kind)
                << ",\"state\":" << quoted(op.state) << ",\"owner\":" << quoted(to_string(op.owner))
                << ",\"start_time_ps\":" << op.start_time_ps
                << ",\"completion_time_ps\":" << op.completion_time_ps
                << ",\"bytes\":" << op.contract.bytes
                << ",\"dependency_operation_ids\":" << strings(op.dependency_operation_ids)
                << ",\"page_ids\":" << strings(op.page_ids)
                << ",\"attributes\":{";
            bool first = true;
            for (const auto &[key, value] : op.attributes) {
                if (!first)
                    out << ',';
                first = false;
                out << quoted(key) << ':' << quoted(value);
            }
            out << "}}";
        }
        out << "],\"network_demands\":[";
        for (size_t i = 0; i < demands.size(); ++i) {
            if (i)
                out << ',';
            const auto &demand = *demands[i];
            if (!operation_indices.count(demand.contract.resource_operation_id))
                throw std::runtime_error("REQUEST_ATTRIBUTION_DEMAND_OPERATION_UNRESOLVED");
            out << "{\"demand_id\":" << quoted(demand.contract.demand_id)
                << ",\"resource_operation_id\":" << quoted(demand.contract.resource_operation_id)
                << ",\"data_request_id\":" << quoted(demand.data_request_id)
                << ",\"source_endpoint\":" << quoted(demand.contract.source_endpoint)
                << ",\"destination_endpoint\":" << quoted(demand.contract.destination_endpoint)
                << ",\"bytes\":" << demand.contract.bytes
                << ",\"earliest_ready_time_ps\":" << demand.earliest_ready_time_ps
                << ",\"source_module\":" << quoted(demand.source_module)
                << ",\"order_domain\":" << quoted(demand.order_domain)
                << ",\"synchronization_scope\":" << quoted(demand.synchronization_scope)
                << ",\"completion_condition\":" << quoted(demand.completion_condition)
                << ",\"dependency_demand_ids\":" << strings(demand.dependency_demand_ids)
                << ",\"collective_type\":" << quoted(demand.collective_type)
                << ",\"algorithm_hint\":" << quoted(demand.algorithm_hint)
                << ",\"concurrent_streams\":"
                << (demand.concurrent_streams ? "true" : "false")
                << ",\"concurrent_flow_count\":" << demand.concurrent_flow_count
                << ",\"collective_rounds\":" << demand.collective_rounds
                << ",\"kv_handoff\":" << (demand.kv_handoff ? "true" : "false")
                << ",\"transfer_purpose\":" << quoted(demand.transfer_purpose)
                << ",\"pd_handoff_id\":" << quoted(demand.pd_handoff_id)
                << ",\"disaggregation_group_id\":"
                << quoted(demand.disaggregation_group_id)
                << ",\"page_ids\":" << strings(demand.page_ids)
                << ",\"source_rank_id\":" << quoted(demand.source_rank_id)
                << ",\"destination_rank_id\":" << quoted(demand.destination_rank_id)
                << ",\"source_device_id\":" << quoted(demand.source_device_id)
                << ",\"destination_device_id\":" << quoted(demand.destination_device_id)
                << ",\"source_device_profile_id\":"
                << quoted(demand.source_device_profile_id)
                << ",\"destination_device_profile_id\":"
                << quoted(demand.destination_device_profile_id) << '}';
        }
        out << "],\"fabric\":" << fabric.to_json() << '}';
        return out.str();
    }
};

} // namespace

void bind_f6b_contracts(const std::string &run_id, MetricsReport &metrics,
                        TailCauseChainReport *tail, S7ExecutionEnvelope &envelope,
                        ValidationReport &validation, const RunBoundDesEvidence *run_bound_des) {
    metrics.schema_version = kMetricsReportSchemaVersion;
    metrics.run_id = run_id;
    populate_metric_percentile_subjects(metrics);
    envelope.schema_version = kS7ExecutionEnvelopeSchemaVersion;
    envelope.run_id = run_id;
    validation.schema_version = kValidationReportSchemaVersion;
    validation.run_id = run_id;

    const std::string request_id = tail != nullptr && tail->explained_entity_kind == "request" &&
                                           tail->explained_entity_id != "unavailable"
                                       ? tail->explained_entity_id
                                       : std::string();
    const size_t request_index = request_metric_index(metrics, request_id);
    const size_t phase_index = tail != nullptr && tail->symptom == "maximum_modeled_request_latency"
                                   ? metrics.system_metrics.phase_fabric_contributions.size()
                                   : dominant_phase_index(metrics, request_id);
    const auto *phase = phase_index < metrics.system_metrics.phase_fabric_contributions.size()
                            ? &metrics.system_metrics.phase_fabric_contributions[phase_index]
                            : nullptr;
    const StructuredSubjectRef request_subject = make_subject("request", request_id);
    const std::string request_pointer = request_index < metrics.request_metrics.size()
                                            ? "/request_metrics/" + std::to_string(request_index)
                                            : std::string();
    const std::string phase_pointer =
        phase != nullptr
            ? "/system_summary/phase_fabric_contributions/" + std::to_string(phase_index)
            : std::string();

    bind_tail_evidence(run_id, metrics, tail, request_id, request_pointer, phase, phase_pointer);

    for (size_t stage_index = 0; stage_index < envelope.stages.size(); ++stage_index) {
        auto &stage = envelope.stages[stage_index];
        stage.subject_refs.clear();
        stage.evidence_refs.clear();
        stage.subject_refs.push_back(make_subject("stage", stage.stage_id));
        if (!request_id.empty()) {
            stage.subject_refs.push_back(request_subject);
        }
        std::string pointer = request_pointer;
        if (phase != nullptr && (stage.stage_kind == "resource_convergence" ||
                                 stage.stage_kind == "fabric_execution")) {
            const auto peers = peer_resource_subjects(*phase);
            stage.subject_refs.insert(stage.subject_refs.end(), peers.begin(), peers.end());
            pointer = phase_pointer;
        }
        if (!pointer.empty()) {
            stage.evidence_refs.push_back(make_evidence_ref(
                run_id, "metrics", metrics.schema_version, pointer, stage.subject_refs.back()));
        }
        if (tail != nullptr && stage.stage_kind == "tail_attribution" &&
            !tail->cause_chain.empty()) {
            const StructuredSubjectRef cause_subject =
                make_subject("cause", tail->cause_chain.front().cause_id);
            stage.subject_refs.push_back(cause_subject);
            stage.evidence_refs.push_back(make_evidence_ref(
                run_id, "tail-cause-chain", tail->schema_version, "/cause_chain/0", cause_subject));
        }
    }

    for (size_t check_index = 0; check_index < validation.checks.size(); ++check_index) {
        auto &check = validation.checks[check_index];
        check.subject_refs.clear();
        check.evidence_refs.clear();
        check.subject_refs.push_back(make_subject("check", check.check_id));
        if (!request_id.empty() && (check.check_id == "runtime_trace_available" ||
                                    check.check_id == "resource_convergence_peer_match" ||
                                    check.check_id == "tail_attribution_attached" ||
                                    check.check_id == "fabric_timeline_available")) {
            check.subject_refs.push_back(request_subject);
        }
        if (check.check_id == "tail_attribution_attached" && tail != nullptr &&
            !tail->cause_chain.empty()) {
            const StructuredSubjectRef cause_subject =
                make_subject("cause", tail->cause_chain.front().cause_id);
            check.subject_refs.push_back(cause_subject);
            check.evidence_refs.push_back(make_evidence_ref(
                run_id, "tail-cause-chain", tail->schema_version, "/cause_chain/0", cause_subject,
                check.status == "pass" ? "available" : "partial"));
        } else if (phase != nullptr && check.check_id == "resource_convergence_peer_match") {
            const auto peers = peer_resource_subjects(*phase);
            check.subject_refs.insert(check.subject_refs.end(), peers.begin(), peers.end());
            check.evidence_refs.push_back(make_evidence_ref(
                run_id, "metrics", metrics.schema_version, phase_pointer, check.subject_refs.back(),
                check.status == "pass" ? "available" : "partial"));
        } else if (!request_pointer.empty() && check.subject_refs.size() > 1) {
            check.evidence_refs.push_back(make_evidence_ref(
                run_id, "metrics", metrics.schema_version, request_pointer, request_subject,
                check.status == "pass" ? "available" : "partial"));
        }
    }

    if (run_bound_des != nullptr) {
        envelope.end_time_ps =
            std::max(envelope.end_time_ps, run_bound_des->state_summary.logical_time_ps);
        const StructuredSubjectRef run_subject = make_subject("run", run_id);
        const StructuredEvidenceRef run_evidence = make_evidence_ref(
            run_id, kRunEvidenceArtifactId, run_bound_des->schema_version, "/run_id", run_subject,
            run_bound_des->fallback_used ? "partial" : "available");
        envelope.evidence_refs.push_back(run_evidence);
        S7ExecutionEnvelopeStage stage;
        stage.stage_id = "s7_partitioned_des_run_evidence";
        stage.subsystem = "S7";
        stage.stage_kind = "partitioned_des_evidence";
        stage.detail = "Run-bound partitioned DES differential and checkpoint metadata are attached.";
        stage.start_time_ps = envelope.start_time_ps;
        stage.end_time_ps = run_bound_des->state_summary.logical_time_ps;
        stage.subject_refs = {make_subject("stage", stage.stage_id), run_subject};
        stage.evidence_refs = {run_evidence};
        envelope.stages.push_back(std::move(stage));

        ValidationCheck check;
        check.check_id = "run_bound_partitioned_des_evidence";
        check.subsystem = "S7";
        check.status = run_bound_des->fallback_used
                           ? "partial"
                           : (run_bound_des->differential.matched ? "pass" : "fail");
        check.detail = run_bound_des->fallback_used
                           ? "Partitioned replay used the declared single-process fallback: " +
                                 run_bound_des->fallback_reason
                           : (run_bound_des->differential.matched
                                  ? "Partitioned replay matched the single-process reference exactly."
                                  : "Partitioned replay did not match the single-process reference.");
        check.subject_refs = {make_subject("check", check.check_id), run_subject};
        check.evidence_refs = {run_evidence};
        validation.checks.push_back(std::move(check));
    }
}

std::string request_attribution_json(const WindTunnelRunRequest &request,
                                     const S7HostResult &host_result,
                                     const MetricsReport &metrics_report,
                                     const ValidationReport &validation_report,
                                     const std::string &run_id) {
    std::map<std::string, size_t> request_metric_indices;
    if (request.artifact_request.request_attribution)
        for (size_t i = 0; i < metrics_report.request_metrics.size(); ++i)
            if (!request_metric_indices.emplace(metrics_report.request_metrics[i].request_id, i)
                     .second)
                throw std::runtime_error("REQUEST_ATTRIBUTION_METRIC_IDENTITY_DUPLICATED");
    std::optional<RequestAttributionEvidence> request_evidence;
    if (request.artifact_request.request_attribution)
        request_evidence.emplace(host_result);
    std::ostringstream request_attributions;
    request_attributions
        << "{\"schema_version\":\"tilesim.request_attribution.v1\",\"run_id\":\""
        << escape_json_string(run_id) << "\",\"requests\":[";
    for (size_t i = 0; i < host_result.request_attribution_reports.size(); ++i) {
        if (i)
            request_attributions << ',';
        auto report = host_result.request_attribution_reports[i];
        const auto metric = request_metric_indices.find(report.explained_entity_id);
        if (metric == request_metric_indices.end())
            throw std::runtime_error("REQUEST_ATTRIBUTION_METRIC_IDENTITY_MISSING");
        const auto metric_index = metric->second;
        report.report_id = run_id + "::request_critical_path::" + report.explained_entity_id;
        bind_tail_evidence(run_id, metrics_report, &report, report.explained_entity_id,
                           "/request_metrics/" + std::to_string(metric_index), nullptr, "");
        request_evidence->bind(run_id, report);
        report.validation_links.push_back("ValidationReport:" + validation_report.report_id);
        S9::apply_tail_attribution_audit(report);
        request_attributions << Core::to_json(report);
    }
    request_attributions << ']';
    if (request_evidence)
        request_attributions
            << ",\"metrics\":" << Core::to_json(metrics_report)
            << ",\"evidence\":"
            << request_evidence->json(
                   run_id, host_result.resource_semantic_report.des_committed_event_digest);
    request_attributions << '}';
    return request_attributions.str();
}

} // namespace wind_tunnel

} // namespace TileSim::Core
