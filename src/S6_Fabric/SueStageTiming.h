#pragma once
#include "Core/TextSupport.h"
#include <algorithm>
#include <cstdint>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <vector>

namespace TileSim::Fabric {
// Observes solver state transitions only. It never schedules or predicts completion.
struct SueStageTiming {
    using Frame = std::tuple<std::string, std::string, uint64_t, uint64_t>;
    using OwnedFrame = std::pair<uint64_t, Frame>;
    struct Span {
        bool entered = false, exited = false, active = false, tx = false, sending = false;
        uint64_t enter = 0, exit = 0, service_start = 0, service = 0, attempts = 0, vc = 0, seq = 0;
        std::string peer;
    };
    struct Confirm {
        uint64_t at = 0, expected = 0;
    };
    struct Control {
        Frame frame;
        uint64_t at = 0, before = 0, after = 0;
        bool nack = false;
    };
    struct Result {
        std::map<std::string, double> values;
        std::string evidence;
    };
    std::ifstream file;
    std::map<std::pair<uint64_t, uint64_t>, std::pair<std::string, std::string>> edges;
    std::map<std::tuple<uint64_t, uint64_t, std::string>, Span> spans;
    std::map<OwnedFrame, Confirm> confirmed, released;
    std::map<OwnedFrame, std::set<uint64_t>> members;
    std::map<Frame, std::set<uint64_t>> transmissions;
    std::vector<Control> controls;
    uint64_t records = 0, last_at = 0;
    static void require(bool value, const char *reason) {
        if (!value)
            throw std::runtime_error(reason);
    }
    static std::string quoted(const std::string &value) {
        return "\"" + Core::escape_json_string(value) + "\"";
    }
    void open(const std::string &directory) {
        std::ifstream graph(directory + "/native-topology.csv");
        std::string line;
        std::getline(graph, line);
        require(line == "side,node,mac,peer_node,peer_mac,rate_bps,meta_xpu,native_port",
                "SUE_STAGE_GRAPH_HEADER_INVALID");
        while (std::getline(graph, line)) {
            std::replace(line.begin(), line.end(), ',', ' ');
            std::istringstream row(line);
            std::string side, mac, peer, extra;
            uint64_t node = 0, dst = 0, rate = 0, meta = 0, port = 0;
            require(bool(row >> side >> node >> mac >> dst >> peer >> rate >> meta >> port) &&
                        !(row >> extra) && node < 6 && dst < 6,
                    "SUE_STAGE_GRAPH_INVALID");
            require(edges.emplace(std::make_pair(node, dst), std::make_pair(mac, peer)).second,
                    "SUE_STAGE_GRAPH_DUPLICATE");
        }
        require(edges.size() == 10, "SUE_STAGE_GRAPH_SCOPE_INVALID");
        for (const auto &[nodes, macs] : edges) {
            const auto reverse = edges.find({nodes.second, nodes.first});
            require(reverse != edges.end() &&
                        reverse->second == std::make_pair(macs.second, macs.first),
                    "SUE_STAGE_GRAPH_PEER_INVALID");
        }
        file.open(directory + "/native-stages.csv");
        std::getline(file, line);
        require(line == "time_ps,event,device_mac,peer_mac,vc,seq,flow_id,transaction,before_"
                        "outstanding,after_outstanding,receiver_expected",
                "SUE_STAGE_HEADER_INVALID");
    }
    void read(uint64_t frontier, const std::map<uint64_t, std::string> &known) {
        file.clear();
        std::string line;
        while (std::getline(file, line)) {
            require(++records <= 1000000, "SUE_STAGE_RECORD_BUDGET");
            std::replace(line.begin(), line.end(), ',', ' ');
            std::istringstream row(line);
            uint64_t at = 0, vc = 0, seq = 0, flow = 0, transaction = 0, before = 0, after = 0,
                     expected = 0;
            std::string event, mac, peer, extra;
            require(bool(row >> at >> event >> mac >> peer >> vc >> seq >> flow >> transaction >>
                         before >> after >> expected) &&
                        !(row >> extra) && at >= 1000000 && at >= last_at && at <= frontier &&
                        vc < 2,
                    "SUE_STAGE_ROW_INVALID");
            last_at = at;
            require(
                std::any_of(edges.begin(), edges.end(),
                            [&](const auto &e) { return e.second == std::make_pair(mac, peer); }),
                "SUE_STAGE_ROW_PEER_INVALID");
            const Frame frame{mac, peer, vc, seq};
            if (event == "ack_applied" || event == "nack_applied") {
                require(flow == 0, "SUE_STAGE_CONTROL_FLOW_INVALID");
                controls.push_back({frame, at, before, after, event == "nack_applied"});
                continue;
            }
            require(known.count(flow) != 0, "SUE_STAGE_FLOW_UNKNOWN");
            if (event == "frame_released") {
                require(expected > seq && before > after && members.count({flow, frame}) != 0 &&
                            released.emplace(OwnedFrame{flow, frame}, Confirm{at, expected}).second,
                        "SUE_STAGE_RELEASE_INVALID");
                continue;
            }
            if (event == "frame_confirmed") {
                require(released.count({flow, frame}) != 0 && released.at({flow, frame}).at <= at,
                        "SUE_STAGE_CONFIRMATION_WITHOUT_RELEASE");
                require(
                    expected > seq && members.count({flow, frame}) != 0 &&
                        confirmed.emplace(OwnedFrame{flow, frame}, Confirm{at, expected}).second,
                    "SUE_STAGE_CONFIRMATION_INVALID");
                continue;
            }
            auto &span = spans[{flow, transaction, mac}];
            if (event == "vc_enter" || event == "ingress_enter") {
                require(!span.entered, "SUE_STAGE_DUPLICATE_ENTER");
                span.entered = true;
                span.sending = event == "vc_enter";
                span.enter = at;
                span.peer = peer;
                span.vc = vc;
                span.seq = seq;
                continue;
            }
            require(span.entered && span.peer == peer && span.vc == vc && span.seq == seq &&
                        at >= span.enter,
                    "SUE_STAGE_IDENTITY_INVALID");
            if (event == "first_or_retry_tx") {
                require(span.sending, "SUE_STAGE_TX_WITHOUT_VC");
                if (!span.tx) {
                    span.tx = true;
                    span.exit = at;
                    span.exited = true;
                }
                members[{flow, frame}].insert(transaction);
                transmissions[frame].insert(at);
            } else if (event == "service_start") {
                require(!span.sending && !span.active && !span.exited,
                        "SUE_STAGE_SERVICE_ORDER_INVALID");
                span.active = true;
                span.service_start = at;
            } else if (event == "service_end") {
                require(!span.sending && span.active && !span.exited && at >= span.service_start,
                        "SUE_STAGE_SERVICE_ORDER_INVALID");
                span.active = false;
                span.service += at - span.service_start;
                ++span.attempts;
            } else if (event == "ingress_exit") {
                require(!span.sending && !span.active && !span.exited,
                        "SUE_STAGE_EXIT_ORDER_INVALID");
                span.exited = true;
                span.exit = at;
                require(span.service <= span.exit - span.enter, "SUE_STAGE_SERVICE_OVERLAP");
            } else
                throw std::runtime_error("SUE_STAGE_EVENT_UNKNOWN");
        }
    }
    Result compose(uint64_t flow, const std::string &phase, uint64_t transaction,
                   const std::vector<uint64_t> &route, uint64_t injection, uint64_t payload,
                   uint64_t finish) {
        require(route.size() >= 3 && route.size() <= 4 && finish >= payload && payload >= injection,
                "SUE_STAGE_COMPOSE_SCOPE_INVALID");
        uint64_t source = 0, vc_wait = 0, delivery = 0, service = 0, ingress_wait = 0, forward = 0,
                 cursor = injection;
        std::ostringstream path;
        path << '[';
        for (size_t i = 0; i + 1 < route.size(); ++i) {
            const auto edge = edges.at({route[i], route[i + 1]});
            const auto &tx = spans.at({flow, transaction, edge.first});
            const auto &rx = spans.at({flow, transaction, edge.second});
            require(tx.entered && tx.sending && tx.tx && rx.entered && !rx.sending && rx.exited &&
                        !rx.active && tx.seq == rx.seq && tx.vc == rx.vc && tx.enter >= cursor &&
                        rx.enter >= tx.exit,
                    "SUE_STAGE_PATH_INCOMPLETE");
            if (i == 0)
                source = tx.enter - injection;
            else
                forward += tx.enter - cursor;
            vc_wait += tx.exit - tx.enter;
            delivery += rx.enter - tx.exit;
            service += rx.service;
            ingress_wait += (rx.exit - rx.enter) - rx.service;
            cursor = rx.exit;
            if (i)
                path << ',';
            path << "{\"sender\":" << quoted(edge.first) << ",\"peer\":" << quoted(edge.second)
                 << ",\"vc\":" << tx.vc << ",\"seq\":" << tx.seq << ",\"vc_enter_ps\":" << tx.enter
                 << ",\"first_tx_ps\":" << tx.exit << ",\"accepted_ingress_ps\":" << rx.enter
                 << ",\"ingress_exit_ps\":" << rx.exit << ",\"service_ps\":" << rx.service
                 << ",\"service_attempts\":" << rx.attempts << '}';
        }
        path << ']';
        require(cursor == payload, "SUE_STAGE_PAYLOAD_BOUNDARY_MISMATCH");
        const auto data_total = source + vc_wait + delivery + service + ingress_wait + forward;
        require(data_total == payload - injection, "SUE_STAGE_DATA_PATH_NOT_ADDITIVE");
        uint64_t last_confirm = 0, owned = 0;
        for (const auto &[key, ids] : members)
            if (key.first == flow) {
                (void)ids;
                ++owned;
                require(confirmed.count(key) != 0, "SUE_STAGE_UNCONFIRMED_FRAME");
                last_confirm = std::max(last_confirm, released.at(key).at);
            }
        require(owned != 0 && std::max(last_confirm, payload) <= finish,
                "SUE_STAGE_RELIABLE_BOUNDARY_MISMATCH");
        const uint64_t actual_finish = std::max(last_confirm, payload);
        std::ostringstream terminal;
        terminal << "{\"kind\":"
                 << quoted(last_confirm > payload    ? "protocol_confirmation"
                           : last_confirm == payload ? "delivery_and_confirmation"
                                                     : "data_delivery")
                 << ",\"last_confirmation_ps\":" << last_confirm << ",\"gating_frames\":[";
        bool comma = false;
        if (last_confirm >= payload)
            for (const auto &[key, confirmation] : released)
                if (key.first == flow && confirmation.at == last_confirm) {
                    const auto &[mac, peer, vc, seq] = key.second;
                    if (comma)
                        terminal << ',';
                    comma = true;
                    terminal << "{\"sender\":" << quoted(mac) << ",\"peer\":" << quoted(peer)
                             << ",\"vc\":" << vc << ",\"seq\":" << seq
                             << ",\"confirmed_ps\":" << confirmation.at
                             << ",\"observed_confirmed_ps\":" << confirmed.at(key).at
                             << ",\"receiver_expected\":" << confirmation.expected
                             << ",\"transactions\":[";
                    bool next = false;
                    for (auto id : members.at(key)) {
                        if (next) {
                            terminal << ',';
                        }
                        next = true;
                        terminal << id;
                    }
                    terminal << "],\"transmit_times_ps\":[";
                    next = false;
                    for (auto at : transmissions.at(key.second)) {
                        if (next) {
                            terminal << ',';
                        }
                        next = true;
                        terminal << at;
                    }
                    terminal << "],\"applied_controls\":[";
                    next = false;
                    for (const auto &control : controls) {
                        const auto &[a, b, c, d] = control.frame;
                        if (control.at == confirmation.at && a == mac && b == peer && c == vc &&
                            control.before > control.after && (control.nack ? d > seq : d >= seq)) {
                            if (next) {
                                terminal << ',';
                            }
                            next = true;
                            terminal << "{\"kind\":" << quoted(control.nack ? "nack" : "ack")
                                     << ",\"seq\":" << d << ",\"at_ps\":" << control.at
                                     << ",\"outstanding_before\":" << control.before
                                     << ",\"outstanding_after\":" << control.after << '}';
                        }
                    }
                    require(next, "SUE_STAGE_TERMINAL_CONTROL_NOT_OBSERVED");
                    terminal << "]}";
                }
        terminal << "]}";
        Result out;
        out.values = {{"native_timing_observed", 1},
                      {"native_timing_delivery_transaction", double(transaction)},
                      {"native_timing_source_wait_ps", double(source)},
                      {"native_timing_vc_wait_ps", double(vc_wait)},
                      {"native_timing_link_delivery_recovery_ps", double(delivery)},
                      {"native_timing_ingress_service_ps", double(service)},
                      {"native_timing_ingress_wait_ps", double(ingress_wait)},
                      {"native_timing_switch_forward_ps", double(forward)},
                      {"native_timing_payload_path_ps", double(data_total)},
                      {"native_timing_confirmation_tail_ps", double(actual_finish - payload)},
                      {"native_timing_completion_observation_ps", double(finish - actual_finish)},
                      {"native_timing_service_total_ps", double(finish - injection)}};
        require(data_total + (actual_finish - payload) + (finish - actual_finish) ==
                    finish - injection,
                "SUE_STAGE_TOTAL_NOT_ADDITIVE");
        std::ostringstream json;
        json << "{\"phase_id\":" << quoted(phase) << ",\"native_flow_id\":" << flow
             << ",\"scope\":\"last_delivered_transaction_operational_path_and_separate_protocol_"
                "terminal\",\"clock\":\"native_sim_ps\",\"selected_delivery_transaction\":"
             << transaction << ",\"injection_ps\":" << injection
             << ",\"payload_delivery_ps\":" << payload << ",\"reliable_completion_ps\":" << finish
             << ",\"delivery_path\":" << path.str() << ",\"terminal\":" << terminal.str()
             << ",\"components_ps\":{";
        comma = false;
        for (const auto &[key, value] : out.values)
            if (key.size() > 3 && key.substr(key.size() - 3) == "_ps") {
                if (comma)
                    json << ',';
                comma = true;
                json << quoted(key) << ':' << uint64_t(value);
            }
        json << "}}";
        out.evidence = json.str();
        return out;
    }
};
} // namespace TileSim::Fabric
