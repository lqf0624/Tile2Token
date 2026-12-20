#include "Core/NetworkWaitAttribution.h"
#include <algorithm>
#include <set>
#include <stdexcept>
#include <tuple>
namespace TileSim::Core {
namespace {
void require(bool condition, const char *reason) {
    if (!condition)
        throw std::runtime_error(std::string("NETWORK_ATTRIBUTION_INVALID: ") + reason);
}
std::vector<NetworkWaitInterval> flow_intervals(const Fabric::ExecutionRecord &flow) {
    using Kind = Fabric::FabricEventKind;
    const auto unresolved = [&](const char *reason) {
        return std::vector<NetworkWaitInterval>{{"network_unresolved", flow.phase_id, "", 0,
                                                 flow.start_time_ps, flow.finish_time_ps,
                                                 "FabricExecutionRecord:" + flow.phase_id, reason}};
    };
    if (flow.module_id == "sue_systemc_scale_up") {
        require(flow.has_service_busy_time && flow.finish_time_ps >= flow.start_time_ps &&
                flow.service_busy_time_ps == flow.finish_time_ps - flow.start_time_ps &&
                flow.resource_annotations.count("sue_evidence_id"), "whole-group service evidence");
        return {{"network_shared_service", flow.phase_id, "domain:"+flow.domain_id, 0, flow.start_time_ps,
                 flow.finish_time_ps, "FabricExecutionRecord:" + flow.phase_id, ""}};
    }
    if (flow.module_id != "flow_scale_up_des" && flow.module_id != "flow_scale_out_des")
        return unresolved("backend event semantics are not supported by this decomposition");
    if (flow.execution_events.empty())
        return unresolved("backend does not provide per-hop service events");
    const auto shared = flow.resource_annotations.find("service_mode");
    if (shared != flow.resource_annotations.end() && shared->second == "shared_link_async") {
        const Fabric::FabricExecutionEvent *start=nullptr, *finish=nullptr, *completion=nullptr;
        for (const auto &event : flow.execution_events) {
            require(event.phase_id==flow.phase_id && event.time_ps>=flow.start_time_ps &&
                    event.time_ps<=flow.finish_time_ps,"shared service event identity or timestamp");
            if (event.kind==Kind::ServiceStart) { require(!start,"duplicate shared start");start=&event; }
            if (event.kind==Kind::ServiceComplete) { require(!finish,"duplicate shared finish");finish=&event; }
            if (event.kind==Kind::TransferComplete) { require(!completion,"duplicate shared completion");completion=&event; }
        }
        require(start && finish && completion && start->time_ps==flow.start_time_ps &&
                finish->time_ps>=start->time_ps && completion->time_ps==flow.finish_time_ps &&
                finish->time_ps<=completion->time_ps && flow.queue_delay_ps==0,
                "shared service boundaries incomplete");
        std::vector<NetworkWaitInterval> parts;
        parts.push_back({"network_shared_service",flow.phase_id,start->link_id,0,start->time_ps,
                         finish->time_ps,"FabricExecutionRecord:"+flow.phase_id,""});
        if (completion->time_ps>finish->time_ps)
            parts.push_back({"network_propagation",flow.phase_id,start->link_id,0,finish->time_ps,
                             completion->time_ps,"FabricExecutionRecord:"+flow.phase_id,""});
        return parts;
    }
    // The hosted path emits one point-to-point demand per transfer. A path may not
    // stand in for an aggregate of concurrent logical flows.
    if (flow.actual_path.size() < 2 ||
        std::set<std::string>(flow.actual_path.begin(), flow.actual_path.end()).size() !=
            flow.actual_path.size())
        return unresolved("per-flow simple path evidence required");
    using Key = std::tuple<size_t, std::string, Kind>;
    std::map<Key, const Fabric::FabricExecutionEvent *> events;
    std::vector<const Fabric::FabricExecutionEvent *> enqueues;
    bool transfer_complete = false;
    size_t losses = 0, retries = 0;
    for (const auto &event : flow.execution_events) {
        require(event.phase_id == flow.phase_id && event.time_ps >= flow.start_time_ps &&
                    event.time_ps <= flow.finish_time_ps,
                "fabric event identity or timestamp");
        if (event.kind == Kind::Enqueue || event.kind == Kind::ServiceStart ||
            event.kind == Kind::ServiceComplete || event.kind == Kind::CreditReturn) {
            if (event.link_id.empty() ||
                !events.emplace(Key{event.attempt, event.link_id, event.kind}, &event).second)
                return unresolved("ambiguous or aggregated per-hop events");
            if (event.kind == Kind::Enqueue)
                enqueues.push_back(&event);
        } else if (event.kind == Kind::TransferComplete) {
            require(!transfer_complete && event.time_ps == flow.finish_time_ps,
                    "transfer completion evidence");
            transfer_complete = true;
        } else if (event.kind == Kind::PacketLoss) {
            ++losses;
        } else if (event.kind == Kind::Retransmission) {
            ++retries;
        }
    }
    if (!transfer_complete || enqueues.empty())
        return unresolved("incomplete per-hop event evidence");
    require(retries == flow.retransmission_count && losses == retries,
            "retry evidence disagrees with transfer count");
    // Stable order is relevant when a zero-duration hop shares an event timestamp.
    std::stable_sort(enqueues.begin(), enqueues.end(),
                     [](const auto *a, const auto *b) { return a->time_ps < b->time_ps; });
    if (flow.retransmission_count >= enqueues.size() ||
        enqueues.size() != (flow.actual_path.size() - 1) * (flow.retransmission_count + 1))
        return unresolved("hop/attempt coverage incomplete");
    std::vector<NetworkWaitInterval> result;
    if (flow.service_delay_ps > 0 &&
        (flow.actual_path.size() != 2 || flow.profile_id.empty() ||
         flow.service_delay_ps % enqueues.size() != 0))
        return unresolved("profile service requires scoped single-hop evidence");
    const auto per_hop_service = flow.service_delay_ps / enqueues.size();
    uint64_t cursor = flow.start_time_ps, queued = 0, serialized = 0;
    size_t index = 0;
    for (const auto *enqueue : enqueues) {
        require(enqueue->attempt == index / (flow.actual_path.size() - 1),
                "attempt ordering mismatch");
        ++index;
        const auto at = [&](Kind kind) -> const Fabric::FabricExecutionEvent * {
            const auto it = events.find({enqueue->attempt, enqueue->link_id, kind});
            return it == events.end() ? nullptr : it->second;
        };
        const auto *start = at(Kind::ServiceStart), *finish = at(Kind::ServiceComplete),
                   *arrival = at(Kind::CreditReturn);
        if (!start || !finish || !arrival)
            return unresolved("missing service or propagation boundary");
        require(enqueue->time_ps == cursor && start->time_ps >= cursor &&
                    finish->time_ps >= start->time_ps && arrival->time_ps >= finish->time_ps,
                "noncontiguous hop service");
        const auto append = [&](const std::string &code, uint64_t end) {
            if (end > cursor)
                result.push_back({code, flow.phase_id, enqueue->link_id, enqueue->attempt, cursor,
                                  end, "FabricExecutionRecord:" + flow.phase_id, ""});
            cursor = end;
        };
        queued += start->time_ps - cursor;
        require(finish->time_ps - start->time_ps >= per_hop_service,
                "profile service exceeds occupied link interval");
        serialized += finish->time_ps - start->time_ps - per_hop_service;
        const std::string prefix = enqueue->attempt ? "network_retry_" : "network_";
        append(prefix + "queue_wait", start->time_ps);
        append(prefix + "serialization", finish->time_ps - per_hop_service);
        append(prefix + "service", finish->time_ps);
        append(prefix + "propagation", arrival->time_ps);
    }
    if (flow.completion_delay_ps > 0) {
        require(flow.finish_time_ps >= cursor && flow.finish_time_ps - cursor == flow.completion_delay_ps,
                "profile completion boundary mismatch");
        result.push_back({"network_completion", flow.phase_id, enqueues.back()->link_id, enqueues.back()->attempt, cursor, flow.finish_time_ps,
                          "FabricExecutionRecord:" + flow.phase_id, ""});
        cursor = flow.finish_time_ps;
    }
    require(cursor == flow.finish_time_ps && queued == flow.queue_delay_ps &&
                serialized == flow.serialization_delay_ps,
            "service partition does not conserve transfer counters or wall time");
    return result;
}
} // namespace
NetworkWaitAttributor::NetworkWaitAttributor(const S7ResourceSemanticReport &report) {
    for (const auto &record : report.des_committed_events)
        require(events_.emplace(record.event.event_id, &record.event).second,
                "duplicate committed event");
    for (const auto &flow : report.fabric_timeline)
        require(flows_.emplace(flow.phase_id, &flow).second, "duplicate transfer identity");
}
std::vector<NetworkWaitInterval>
NetworkWaitAttributor::explain(const std::string &stage_start,
                               const std::string &stage_finish) const {
    const auto lookup = [&](const std::string &id) {
        const auto it = events_.find(id);
        require(it != events_.end(), "missing committed event");
        return it->second;
    };
    const auto *start = lookup(stage_start), *finish = lookup(stage_finish);
    require(start->event_kind == "stage_submit" && finish->event_kind == "stage_complete" &&
                start->subject_id == finish->subject_id,
            "stage identity mismatch");
    const auto parent = [&](const SimulationEventContract *event) {
        require(event->dependency_event_ids.size() == 1, "unique committed cause required");
        const auto *p = lookup(event->dependency_event_ids.front());
        require(p->event_time_ps <= event->event_time_ps, "cause after effect");
        return p;
    };
    struct Step {
        const SimulationEventContract *ready;
        const SimulationEventContract *posted;
        const SimulationEventContract *credit_release;
        const SimulationEventContract *completion;
        const Fabric::ExecutionRecord *flow;
    };
    std::vector<Step> reverse;
    std::set<std::string> visited;
    auto *node = parent(finish);
    require(node->event_time_ps == finish->event_time_ps, "stage completes after network cause");
    while (node->event_id != start->event_id) {
        require(visited.insert(node->event_id).second && node->event_kind == "network_complete",
                "network cause chain cycle or unsupported boundary");
        const auto *ready = parent(node);
        const SimulationEventContract *posted = nullptr;
        const SimulationEventContract *credit_release = nullptr;
        const auto *wire = node;
        if (ready->event_kind == "network_wire_complete") {
            wire = ready;
            posted = parent(wire);
            require(wire->subject_id == node->subject_id && posted->subject_id == node->subject_id &&
                        posted->event_kind == "network_proxy_posted" &&
                        !posted->dependency_event_ids.empty() && posted->dependency_event_ids.size() <= 2,
                    "network proxy event chain mismatch");
            ready = nullptr;
            for (const auto &id : posted->dependency_event_ids) {
                const auto *cause = lookup(id);
                require(cause->event_time_ps <= posted->event_time_ps, "proxy cause after post");
                if (cause->event_kind == "network_ready" && cause->subject_id == node->subject_id) {
                    require(!ready, "duplicate proxy readiness");
                    ready = cause;
                } else {
                    require(!credit_release && cause->event_kind == "network_complete",
                            "proxy credit dependency must complete a prior transfer");
                    credit_release = cause;
                }
            }
            require(ready, "proxy readiness missing");
        }
        if (ready->event_kind == "network_result_ready") {
            require(ready->subject_id==node->subject_id && ready->event_time_ps==node->event_time_ps &&
                    ready->dependency_event_ids.size()==2,"async completion boundary invalid");
            const SimulationEventContract *original=nullptr;
            bool service_evidence=false;
            for (const auto &dependency : ready->dependency_event_ids) {
                const auto *cause=lookup(dependency);
                require(cause->event_time_ps<=ready->event_time_ps,"async cause after completion");
                if (cause->event_kind=="network_ready" && cause->subject_id==node->subject_id) {
                    require(!original,"duplicate async readiness"); original=cause;
                } else service_evidence=true;
            }
            require(original && service_evidence,"async service/readiness evidence missing");
            ready=original;
        }
        require(ready->event_kind == "network_ready" && ready->subject_id == node->subject_id,
                "demand identity mismatch");
        const auto flow = flows_.find(node->subject_id);
        require(flow != flows_.end(), "missing transfer evidence");
        const auto fabric_start = posted ? posted->event_time_ps : ready->event_time_ps;
        // Synchronous domain-server modules distinguish admission from service.
        const auto &record = *flow->second;
        const bool queued_domain = (record.module_id == "sue_systemc_scale_up" ||
                                    record.module_id == "generic_scale_up_des") &&
            record.start_time_ps > fabric_start && record.start_time_ps <= record.finish_time_ps &&
            record.start_time_ps - fabric_start == record.queue_delay_ps;
        require((record.start_time_ps == fabric_start || queued_domain) &&
                    flow->second->release_time_ps == fabric_start &&
                    flow->second->finish_time_ps == wire->event_time_ps,
                "fabric and committed timeline disagree");
        reverse.push_back({ready, posted, credit_release, node, flow->second});
        node = parent(ready);
    }
    std::reverse(reverse.begin(), reverse.end());
    std::vector<NetworkWaitInterval> result;
    uint64_t cursor = start->event_time_ps;
    for (const auto &step : reverse) {
        require(step.ready->event_time_ps >= cursor, "overlapping critical branch");
        if (step.ready->event_time_ps > cursor)
            result.push_back({"network_release_wait", step.flow->phase_id, "", 0, cursor,
                              step.ready->event_time_ps,
                              "DESCommittedEvent:" + step.ready->event_id, ""});
        auto post_begin = step.ready->event_time_ps;
        if (step.credit_release && step.credit_release->event_time_ps > post_begin) {
            result.push_back({"network_proxy_credit_wait", step.flow->phase_id, "", 0, post_begin,
                              step.credit_release->event_time_ps,
                              "DESCommittedEvent:" + step.credit_release->event_id, ""});
            post_begin = step.credit_release->event_time_ps;
        }
        if (step.posted && step.posted->event_time_ps > post_begin)
            result.push_back({"network_proxy_post_wait", step.flow->phase_id, "", 0, post_begin,
                              step.posted->event_time_ps,
                              "DESCommittedEvent:" + step.posted->event_id, ""});
        if (step.flow->start_time_ps > step.flow->release_time_ps)
            result.push_back({"network_queue_wait",step.flow->phase_id,"domain:"+step.flow->domain_id,0,
                              step.flow->release_time_ps,step.flow->start_time_ps,
                              "FabricExecutionRecord:"+step.flow->phase_id,""});
        const auto pieces = flow_intervals(*step.flow);
        result.insert(result.end(), pieces.begin(), pieces.end());
        if (step.posted && step.completion->event_time_ps > step.flow->finish_time_ps)
            result.push_back({"network_proxy_completion_wait", step.flow->phase_id, "", 0,
                              step.flow->finish_time_ps, step.completion->event_time_ps,
                              "DESCommittedEvent:" + step.completion->event_id, ""});
        cursor = step.completion->event_time_ps;
    }
    require(cursor == finish->event_time_ps, "critical network chain incomplete");
    return result;
}
} // namespace TileSim::Core
