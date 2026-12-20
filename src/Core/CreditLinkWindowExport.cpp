#include "Core/CreditLinkWindowExport.h"
#include "Core/TextSupport.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
namespace TileSim::Core {
ExportedCreditLinkWindow export_credit_link_window(const S7HostResult &host,
                                                   const CreditLinkWindowSelection &selection,
                                                   const CycleToolchainIdentity &toolchain) {
    const auto &report = host.resource_semantic_report;
    if (!report.result.succeeded() || report.des_committed_event_digest.empty() ||
        (report.scheduling_path != "dense_runtime_global_des_v1" &&
         report.scheduling_path != "recorded_batch_structure_global_des_v1") ||
        selection.window_id.empty() || selection.source_endpoint.empty() ||
        selection.destination_endpoint.empty() ||
        selection.source_endpoint == selection.destination_endpoint || !selection.clock_period_ps ||
        selection.measurement_end_ps <= selection.measurement_start_ps)
        throw std::runtime_error("CYCLE_EXPORT_SCOPE_INVALID");
    const auto cycle = [&](uint64_t time) {
        return time / selection.clock_period_ps +
               (time % selection.clock_period_ps != 0 ? 1ULL : 0ULL);
    };
    const auto warmup = cycle(selection.measurement_start_ps),
               end = cycle(selection.measurement_end_ps);
    if (end <= warmup || end > 1000000 || !selection.drain_cycle_limit ||
        selection.drain_cycle_limit > 1000000)
        throw std::runtime_error("CYCLE_EXPORT_BUDGET_INVALID");
    std::map<std::string, uint64_t> ready, release;
    for (const auto &record : report.des_committed_events)
        if (record.event.event_kind == "network_ready")
            if (!ready.emplace(record.event.subject_id, record.event.event_time_ps).second)
                throw std::runtime_error("CYCLE_EXPORT_DUPLICATE_READY");
    std::map<std::string, const NetworkDemandRecord *> demands;
    for (const auto &demand : report.network_demands)
        if (!demands.emplace(demand.contract.demand_id, &demand).second)
            throw std::runtime_error("CYCLE_EXPORT_DUPLICATE_DEMAND");
    std::map<std::string, std::pair<size_t, std::string>> ingress;
    std::vector<const NetworkDemandRecord *> selected;
    std::set<std::string> seen_flows;
    std::string selected_link;
    for (const auto &flow : report.fabric_timeline) {
        if (!seen_flows.insert(flow.phase_id).second)
            throw std::runtime_error("CYCLE_EXPORT_DUPLICATE_FLOW");
        const auto demand = demands.find(flow.phase_id);
        if (demand == demands.end() || !ready.count(flow.phase_id) ||
            ready.at(flow.phase_id) != flow.release_time_ps ||
            flow.start_time_ps != flow.release_time_ps)
            throw std::runtime_error("CYCLE_EXPORT_TRANSIT_INGRESS_UNAVAILABLE");
        if (flow.release_time_ps >= selection.measurement_end_ps)
            continue;
        if (flow.actual_path.empty())
            throw std::runtime_error("CYCLE_EXPORT_PATH_EVIDENCE_REQUIRED");
        if (flow.actual_path.front() != demand->second->contract.source_endpoint ||
            flow.actual_path.back() != demand->second->contract.destination_endpoint)
            throw std::runtime_error("CYCLE_EXPORT_TRANSIT_INGRESS_UNAVAILABLE");
        size_t selected_hop = flow.actual_path.size();
        for (size_t hop = 1; hop < flow.actual_path.size(); ++hop)
            if (flow.actual_path[hop - 1] == selection.source_endpoint &&
                flow.actual_path[hop] == selection.destination_endpoint) {
                if (selected_hop != flow.actual_path.size())
                    throw std::runtime_error("CYCLE_EXPORT_AMBIGUOUS_HOP");
                selected_hop = hop - 1;
            }
        if (selected_hop == flow.actual_path.size())
            continue;
        if (flow.retransmission_count)
            throw std::runtime_error("CYCLE_EXPORT_RETRANSMISSION_UNSUPPORTED");
        if (flow.module_id != "flow_scale_up_des" && flow.module_id != "flow_scale_out_des")
            throw std::runtime_error("CYCLE_EXPORT_HOP_BACKEND_UNSUPPORTED");
        using Kind = Fabric::FabricEventKind;
        std::vector<const Fabric::FabricExecutionEvent *> entries;
        std::map<std::pair<std::string, Kind>, const Fabric::FabricExecutionEvent *> events;
        bool completed = false;
        for (const auto &event : flow.execution_events) {
            if (event.phase_id != flow.phase_id || event.attempt ||
                event.time_ps < flow.start_time_ps || event.time_ps > flow.finish_time_ps)
                throw std::runtime_error("CYCLE_EXPORT_HOP_EVIDENCE_INVALID");
            if (event.kind == Kind::PacketLoss || event.kind == Kind::Retransmission)
                throw std::runtime_error("CYCLE_EXPORT_RETRANSMISSION_UNSUPPORTED");
            if (event.kind == Kind::Enqueue || event.kind == Kind::ServiceStart ||
                event.kind == Kind::ServiceComplete || event.kind == Kind::CreditReturn) {
                if (event.link_id.empty() || event.port_id != event.link_id + "::egress" ||
                    !events.emplace(std::make_pair(event.link_id, event.kind), &event).second)
                    throw std::runtime_error("CYCLE_EXPORT_HOP_EVIDENCE_INVALID");
                if (event.kind == Kind::Enqueue)
                    entries.push_back(&event);
            }
            if (event.kind == Kind::TransferComplete) {
                if (completed || event.time_ps != flow.finish_time_ps)
                    throw std::runtime_error("CYCLE_EXPORT_HOP_EVIDENCE_INVALID");
                completed = true;
            }
        }
        if (!completed || entries.size() + 1 != flow.actual_path.size() ||
            events.size() != 4 * entries.size() ||
            std::set<std::string>(flow.actual_path.begin(), flow.actual_path.end()).size() !=
                flow.actual_path.size())
            throw std::runtime_error("CYCLE_EXPORT_TRANSIT_INGRESS_UNAVAILABLE");
        uint64_t cursor = flow.start_time_ps;
        size_t hop_index = 0;
        for (const auto *entry : entries) {
            const auto edge = flow.link_endpoints.find(entry->link_id);
            if (edge == flow.link_endpoints.end() ||
                edge->second.first != flow.actual_path[hop_index] ||
                edge->second.second != flow.actual_path[hop_index + 1])
                throw std::runtime_error("CYCLE_EXPORT_LINK_PATH_MISMATCH");
            ++hop_index;
            auto get = [&](Kind kind) {
                const auto found = events.find({entry->link_id, kind});
                if (found == events.end())
                    throw std::runtime_error("CYCLE_EXPORT_HOP_EVIDENCE_INVALID");
                return found->second->time_ps;
            };
            const auto start = get(Kind::ServiceStart), finish = get(Kind::ServiceComplete),
                       arrival = get(Kind::CreditReturn);
            if (entry->time_ps != cursor || start < cursor || finish < start || arrival < finish)
                throw std::runtime_error("CYCLE_EXPORT_HOP_EVIDENCE_INVALID");
            cursor = arrival;
        }
        if (cursor != flow.finish_time_ps)
            throw std::runtime_error("CYCLE_EXPORT_HOP_EVIDENCE_INVALID");
        const auto *entry = entries.at(selected_hop);
        if (entry->time_ps >= selection.measurement_end_ps)
            continue;
        if (!selected_link.empty() && selected_link != entry->link_id)
            throw std::runtime_error("CYCLE_EXPORT_AMBIGUOUS_PHYSICAL_LINK");
        selected_link = entry->link_id;
        release.emplace(flow.phase_id, entry->time_ps);
        ingress.emplace(flow.phase_id, std::make_pair(selected_hop, entry->link_id));
        selected.push_back(demand->second);
    }
    // Without every released demand's path, absence from this link cannot be proved.
    for (const auto &[id, demand] : demands) {
        (void)demand;
        if (!ready.count(id) ||
            (ready.at(id) < selection.measurement_end_ps && !seen_flows.count(id)))
            throw std::runtime_error("CYCLE_EXPORT_READY_REQUIRED");
    }
    std::sort(selected.begin(), selected.end(), [&](const auto *a, const auto *b) {
        return std::make_pair(release.at(a->contract.demand_id), a->contract.demand_id) <
               std::make_pair(release.at(b->contract.demand_id), b->contract.demand_id);
    });
    ExportedCreditLinkWindow out;
    uint64_t bytes = 0;
    for (const auto *demand : selected) {
        const auto &d = demand->contract;
        const auto vc = selection.virtual_channels.find(d.demand_id);
        if (vc == selection.virtual_channels.end() ||
            vc->second >= Fabric::kCreditLinkVirtualChannels || !d.bytes)
            throw std::runtime_error("CYCLE_EXPORT_VC_OR_BYTES_INVALID");
        const auto op =
            std::find_if(report.operations.begin(), report.operations.end(), [&](const auto &item) {
                return item.contract.operation_id == d.resource_operation_id;
            });
        if (op == report.operations.end() || !op->attributes.count("partition_reference") ||
            op->attributes.at("partition_reference").empty())
            throw std::runtime_error("CYCLE_EXPORT_PARTITION_REQUIRED");
        if (d.bytes > std::numeric_limits<uint64_t>::max() - bytes ||
            1 + (d.bytes - 1) / 64 > 100000 - out.messages.size())
            throw std::runtime_error("CYCLE_EXPORT_MESSAGE_LIMIT");
        bytes += d.bytes;
        for (uint64_t offset = 0; offset < d.bytes;) {
            const auto count = std::min<uint64_t>(64, d.bytes - offset);
            const auto id = out.messages.size() + 1;
            out.messages.push_back(
                {true, vc->second, id, static_cast<size_t>(count), cycle(release.at(d.demand_id))});
            out.identities.push_back(
                {id, offset, count, release.at(d.demand_id), d.demand_id, d.resource_operation_id,
                 op->contract.fragment_id, op->attributes.at("partition_reference"),
                 demand->data_request_id, ready.at(d.demand_id), ingress.at(d.demand_id).first,
                 ingress.at(d.demand_id).second});
            offset += count;
        }
    }
    if (out.messages.empty())
        throw std::runtime_error("CYCLE_EXPORT_EMPTY_SELECTION");
    auto &window = out.window;
    window.window_id = selection.window_id;
    window.boundary = Fabric::make_credit_link_des_boundary(
        "dense::" + host.execution_result.runtime_event_trace.trace_name, "offline-rtl-replay",
        selection.window_id, selection.window_id, 0, bytes, report.des_committed_event_digest);
    window.toolchain = toolchain;
    window.clock_period_ps = selection.clock_period_ps;
    window.warm_up_cycles = warmup;
    window.measurement_cycles = end - warmup;
    window.drain_cycle_limit = selection.drain_cycle_limit;
    window.timeout_ms = selection.timeout_ms;
    window.replay_arrivals_during_warmup = true;
    const auto valid = validate_cycle_window_request(window, true);
    if (!valid.succeeded())
        throw std::runtime_error("CYCLE_EXPORT_WINDOW_INVALID");
    return out;
}
CreditLinkWindowSelection parse_credit_link_selection(const JsonObject &object) {
    const std::set<std::string> fields = {
        "window_id",          "source_endpoint", "destination_endpoint", "measurement_start_ps",
        "measurement_end_ps", "clock_period_ps", "virtual_channels",     "drain_cycle_limit",
        "timeout_ms"};
    if (object.size() != fields.size())
        throw std::runtime_error("CYCLE_SELECTION_FIELDS_REQUIRED");
    for (const auto &[key, value] : object) {
        (void)value;
        if (!fields.count(key))
            throw std::runtime_error("CYCLE_SELECTION_UNKNOWN_FIELD");
    }
    const auto integer = [](const JsonValue &value) {
        if (!value.is_number())
            throw std::runtime_error("CYCLE_SELECTION_INTEGER_REQUIRED");
        const auto n = value.as_number();
        if (!std::isfinite(n) || n < 0 || n > 9007199254740991. || std::floor(n) != n)
            throw std::runtime_error("CYCLE_SELECTION_INTEGER_RANGE");
        return static_cast<uint64_t>(n);
    };
    const auto text = [&](const char *key) {
        const auto &value = object.at(key);
        if (!value.is_string() || value.as_string().empty())
            throw std::runtime_error("CYCLE_SELECTION_ID_REQUIRED");
        return value.as_string();
    };
    CreditLinkWindowSelection out;
    out.window_id = text("window_id");
    out.source_endpoint = text("source_endpoint");
    out.destination_endpoint = text("destination_endpoint");
    out.measurement_start_ps = integer(object.at("measurement_start_ps"));
    out.measurement_end_ps = integer(object.at("measurement_end_ps"));
    out.clock_period_ps = integer(object.at("clock_period_ps"));
    out.drain_cycle_limit = integer(object.at("drain_cycle_limit"));
    out.timeout_ms = integer(object.at("timeout_ms"));
    if (!object.at("virtual_channels").is_object())
        throw std::runtime_error("CYCLE_SELECTION_VC_MAP_REQUIRED");
    for (const auto &[id, value] : object.at("virtual_channels").as_object())
        out.virtual_channels[id] = integer(value);
    return out;
}
std::string to_json(const ExportedCreditLinkWindow &exported) {
    const auto quote = [](const std::string &s) { return "\"" + escape_json_string(s) + "\""; };
    const auto &window = exported.window;
    std::ostringstream out;
    out << "{\"schema_version\":\"tilesim.credit_link_export.v1\",\"claim_scope\":"
        << quote(exported.claim_scope) << ",\"window_id\":" << quote(window.window_id)
        << ",\"boundary\":" << to_json(window.boundary)
        << ",\"clock_period_ps\":" << window.clock_period_ps
        << ",\"warm_up_cycles\":" << window.warm_up_cycles
        << ",\"measurement_cycles\":" << window.measurement_cycles
        << ",\"drain_cycle_limit\":" << window.drain_cycle_limit
        << ",\"timeout_ms\":" << window.timeout_ms
        << ",\"toolchain\":{\"backend_name\":" << quote(window.toolchain.backend_name)
        << ",\"backend_version\":" << quote(window.toolchain.backend_version)
        << ",\"rtl_source_hash\":" << quote(window.toolchain.rtl_source_hash)
        << ",\"build_manifest_hash\":" << quote(window.toolchain.build_manifest_hash) << '}'
        << ",\"replay_arrivals_during_warmup\":true,\"messages\":[";
    for (size_t i = 0; i < exported.messages.size(); ++i) {
        if (i)
            out << ',';
        const auto &m = exported.messages[i];
        const auto &id = exported.identities.at(i);
        out << "{\"message_id\":" << m.message_id << ",\"virtual_channel\":" << m.virtual_channel
            << ",\"release_cycle\":" << m.release_cycle << ",\"bytes\":" << id.bytes
            << ",\"byte_offset\":" << id.byte_offset
            << ",\"release_time_ps\":" << id.release_time_ps
            << ",\"demand_id\":" << quote(id.demand_id)
            << ",\"operation_id\":" << quote(id.operation_id)
            << ",\"fragment_id\":" << quote(id.fragment_id)
            << ",\"partition_reference\":" << quote(id.partition_reference)
            << ",\"data_request_id\":" << quote(id.data_request_id)
            << ",\"source_ready_time_ps\":" << id.source_ready_time_ps
            << ",\"path_hop_index\":" << id.path_hop_index
            << ",\"ingress_link_id\":" << quote(id.ingress_link_id) << '}';
    }
    out << "]}";
    return out.str();
}
} // namespace TileSim::Core
