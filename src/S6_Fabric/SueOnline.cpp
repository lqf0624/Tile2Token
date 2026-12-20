#include "Core/JsonValue.h"
#include "Core/TextSupport.h"
#include "S6_Fabric/SueFabricModule.h"
#include "Core/Sha256.h"
#include "SueGraphTopology.h"
#include "SueStageTiming.h"
#include "SueVcGates.h"
#include "SueWaitLinks.h"
#include <algorithm>
#include <cmath>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <optional>
#include <poll.h>
#include <signal.h>
#include <sstream>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

namespace TileSim::Fabric {
struct SueFabricModule::OnlineState {
    struct Pending {
        TransferRequest request;
        SimTime submitted = 0, release = 0;
        size_t received = 0;
        bool injected = false;
        std::vector<FabricExecutionEvent> events;
        uint64_t native_id = 0;
        std::set<uint64_t> received_transactions;
        uint64_t vc = 0;
        std::map<uint64_t, uint64_t> bytes_by_port;
        std::map<std::string, std::pair<std::string, std::string>> physical_links;
        std::map<std::string, uint64_t> link_logical_bytes;
        uint64_t plane = 0;
        uint64_t last_transaction = 0;
    };
    int fd = -1;
    pid_t pid = -1;
    uint64_t epoch = 0, origin = 0, native_ps = 1000000, steps = 0, injected = 0, received = 0;
    uint64_t queued = 0, credits = 0, pending_credits = 0, wire = 0, total = 0,
             verified_transactions = 0, native_total = 0, native_received = 0;
    bool valid = true;
    std::string directory, buffered;
    std::ifstream receipts;
    std::map<std::string, Pending> active;
    std::set<std::string> seen;
    std::vector<std::string> boundaries;
    std::map<std::pair<std::string, std::string>, std::deque<std::string>> byte_order;
    std::map<uint64_t, std::string> native_phases;
    std::map<std::string, uint64_t> source_vcs;
    std::unique_ptr<SueWaitLinks> wait_links;
    std::vector<std::string> wait_records;
    std::unique_ptr<SueVcGates> gates;
    std::vector<std::string> gate_records;
    std::unique_ptr<SueStageTiming> timing;
    std::vector<std::string> timing_records;
    uint64_t flow_limit = 64, byte_limit = 4194304;
    uint64_t submit_limit_ps = 100000000, native_limit_ps = 200000000;
    bool graph = false, chain = false;
    bool next_event_hint = false;
    uint64_t next_event_ns = 0;
    std::map<std::pair<std::string, std::string>, std::vector<LinkSpec>> routes;
    uint64_t planes = 1;
    std::vector<std::string> switches;
    std::map<std::string, uint64_t> source_planes;
    std::map<uint64_t, uint64_t> received_by_vc;
    uint64_t ports = 1;
    std::string hub;
    bool drain_enabled = false, drain_completed = false;
    uint64_t last_payload_global_ps = 0, drain_native_ps = 0, drain_queries = 0;
    std::map<std::string, std::vector<std::string>> port_links;
    std::map<uint64_t, uint64_t> bytes_by_port;
    std::map<std::string, uint64_t> declared_budget;
    bool llr_stream = false;
    std::ifstream flow_acks;
    std::map<std::string, TransferResult> reliable_flows;
    bool llr_mode = false;
    uint64_t llr_enabled = 0, llr_outstanding = 0, llr_control = 0, llr_wire = 0,
             llr_retransmissions = 0, llr_data_drops = 0, llr_ack_drops = 0, llr_payload = 0,
             llr_duplicates = 0, llr_timers = 0, llr_budget_ps = 0, last_reliable_global_ps = 0;
    std::optional<TransferResult> reliable_result;
    std::string reliable_phase;

    ~OnlineState() {
        if (fd >= 0)
            close(fd);
        if (pid > 0) {
            for (int i = 0; i < 100; ++i) {
                if (waitpid(pid, nullptr, WNOHANG) == pid)
                    return;
                usleep(1000);
            }
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
        }
    }
    void send(const std::string &line) {
        std::string s = line + "\n";
        size_t offset = 0;
        while (offset < s.size()) {
            auto n = ::send(fd, s.data() + offset, s.size() - offset, MSG_NOSIGNAL);
            if (n <= 0)
                throw std::runtime_error("SUE_ONLINE_PIPE_WRITE_FAILED");
            offset += size_t(n);
        }
    }
    void reply(const std::string &expected) {
        for (;;) {
            const auto newline = buffered.find('\n');
            if (newline != std::string::npos) {
                auto line = buffered.substr(0, newline);
                buffered.erase(0, newline + 1);
                if (line.rfind("TILESIM_NATIVE ", 0) != 0)
                    continue;
                std::istringstream input(line);
                std::string prefix, status, extra;
                uint64_t at = 0, q = 0, c = 0, p = 0, w = 0;
                bool invalid = !(input >> prefix >> status >> at >> q >> c >> p >> w);
                if (llr_mode)
                    invalid =
                        invalid || !(input >> llr_enabled >> llr_outstanding >> llr_control >>
                                     llr_wire >> llr_retransmissions >> llr_data_drops >>
                                     llr_ack_drops >> llr_payload >> llr_duplicates >> llr_timers);
                if (next_event_hint)
                    invalid = invalid || !(input >> next_event_ns) ||
                              (next_event_ns != 0 && next_event_ns < at / 1000);
                if (invalid || input >> extra ||
                    (expected == "DRAIN_STATE" ? (status != "DRAINED" && status != "DRAIN_PENDING")
                                               : status != expected) ||
                    at < native_ps || at > native_limit_ps)
                    throw std::runtime_error("SUE_ONLINE_PROTOCOL_INVALID");
                if (expected == "DRAIN_STATE")
                    drain_completed = status == "DRAINED";
                native_ps = at;
                queued = q;
                credits = c;
                pending_credits = p;
                wire = w;
                return;
            }
            pollfd event{fd, POLLIN, 0};
            if (poll(&event, 1, 2000) <= 0)
                throw std::runtime_error("SUE_ONLINE_REPLY_TIMEOUT");
            char chunk[4096];
            const auto n = read(fd, chunk, sizeof(chunk));
            if (n <= 0)
                throw std::runtime_error("SUE_ONLINE_CHILD_EXITED");
            buffered.append(chunk, size_t(n));
            if (buffered.size() > 1048576)
                throw std::runtime_error("SUE_ONLINE_REPLY_BUDGET");
        }
    }
};
void SueFabricModule::start_online(SimTime now) {
    if (online_)
        return;
    std::string why;
    if (!validate_domain_spec(why))
        throw std::runtime_error(why);
    const auto binary = parameter("online_backend_executable");
    if (!std::filesystem::path(binary).is_absolute() || !std::filesystem::is_regular_file(binary))
        throw std::runtime_error("SUE_ONLINE_BACKEND_UNAVAILABLE");
    const auto manifest_path = binary + ".tilesim.json";
    std::ifstream mf(manifest_path);
    std::ostringstream raw;
    raw << mf.rdbuf();
    auto manifest = Core::JsonParser(raw.str()).parse();
    const auto &mo = manifest.as_object();
    if (Core::get_string(mo, "schema") != "tilesim.sue.online-backend.v1" ||
        Core::get_string(mo, "upstream_revision") != "236a5f3c64c0033c03f9e0ea2d494cc23c45d086")
        throw std::runtime_error("SUE_ONLINE_BACKEND_IDENTITY_INVALID");
    const bool stage_timing = parameter("online_timing_attribution") == "stage_spans_v1";
    if (stage_timing &&
        (!Core::get_bool(mo, "supports_native_stage_timing") ||
         Core::get_string(mo, "native_stage_contract") != "tilesim.native_stage_intervals.v1"))
        throw std::runtime_error("SUE_STAGE_BACKEND_REQUIRED");
    const bool vc_gates = parameter("online_vc_gate_attribution") == "state_gates_v1";
    if (vc_gates &&
        (!Core::get_bool(mo, "supports_native_vc_gates") ||
         Core::get_string(mo, "native_vc_gate_contract") != "tilesim.native_vc_gates.v1"))
        throw std::runtime_error("SUE_GATE_BACKEND_REQUIRED");
    const bool wait_links = parameter("online_wait_link_attribution") == "wait_links_v1";
    if (wait_links &&
        (!Core::get_bool(mo, "supports_native_wait_links") ||
         Core::get_string(mo, "native_wait_link_contract") != "tilesim.native_wait_links.v1"))
        throw std::runtime_error("SUE_WAIT_LINK_BACKEND_REQUIRED");
    const bool graph = parameter("online_topology") == "declared_graph_v1";
    const bool chain = graph || parameter("online_topology") == "two_switch_chain_v1";
    if (graph &&
        (!Core::get_bool(mo, "supports_declared_graph") ||
         Core::get_string(mo, "graph_route_contract") != "shortest_hops_native_node_order_v1"))
        throw std::runtime_error("SUE_GRAPH_BACKEND_REQUIRED");
    if (!graph && Core::get_bool(mo, "supports_declared_graph"))
        throw std::runtime_error("SUE_GRAPH_POLICY_REQUIRED");
    if (chain && !graph && !Core::get_bool(mo, "supports_two_switch_chain"))
        throw std::runtime_error("SUE_CHAIN_BACKEND_REQUIRED");
    if (!chain && Core::get_bool(mo, "supports_two_switch_chain"))
        throw std::runtime_error("SUE_CHAIN_POLICY_REQUIRED");
    const bool llr = !native_llr_.empty(), stream = native_llr_.count("stream") != 0;
    if (stream &&
        (!Core::get_bool(mo, "supports_native_llr_stream") ||
         Core::get_string(mo, "native_llr_flow_contract") != "tilesim.native_llr_flow_ack.v1"))
        throw std::runtime_error("SUE_LLR_STREAM_BACKEND_REQUIRED");
    if (native_llr_.count("chain") &&
        (!Core::get_bool(mo, "supports_chain_native_llr") ||
         Core::get_string(mo, "native_llr_route_contract") != "tilesim.native_llr_route_ack.v1"))
        throw std::runtime_error("SUE_LLR_CHAIN_BACKEND_REQUIRED");
    if (llr && (!Core::get_bool(mo, "supports_native_llr_observation") ||
                Core::get_string(mo, "native_llr_state_contract") != "tilesim.native_llr_state.v1"))
        throw std::runtime_error("SUE_LLR_OBSERVATION_BACKEND_REQUIRED");
    if (!llr && Core::get_bool(mo, "supports_native_llr_observation"))
        throw std::runtime_error("SUE_LLR_POLICY_REQUIRED");
    const auto identity = parameter("byte_identity");
    if (!identity.empty() && identity != "transaction_v1")
        throw std::runtime_error("SUE_ONLINE_BYTE_IDENTITY_UNSUPPORTED");
    if (identity == "transaction_v1" && !Core::get_bool(mo, "supports_transaction_identity"))
        throw std::runtime_error("SUE_ONLINE_TRANSACTION_BACKEND_REQUIRED");
    const auto padding = parameter("transaction_padding");
    if (!padding.empty() && (identity != "transaction_v1" || padding != "zero_pad_256_v1"))
        throw std::runtime_error("SUE_ONLINE_PADDING_SCOPE_INVALID");
    std::map<std::string, uint64_t> source_vcs;
    const auto vcs = parameter("online_source_vcs");
    if (!vcs.empty()) {
        if (identity != "transaction_v1")
            throw std::runtime_error("SUE_ONLINE_VC_REQUIRES_TRANSACTION_IDENTITY");
        if (vcs.size() > 4096)
            throw std::runtime_error("SUE_ONLINE_VC_POLICY_TOO_LARGE");
        const auto policy = Core::JsonParser(vcs).parse();
        for (const auto &[source, value] : policy.as_object()) {
            if (std::find(endpoints_.begin(), endpoints_.end(), source) == endpoints_.end() ||
                !value.is_number())
                throw std::runtime_error("SUE_ONLINE_VC_POLICY_INVALID");
            const double vc = value.as_number();
            if (!std::isfinite(vc) || vc < 0 || vc > 3 || vc != std::floor(vc))
                throw std::runtime_error("SUE_ONLINE_VC_POLICY_INVALID");
            source_vcs.emplace(source, static_cast<uint64_t>(vc));
        }
    }
    if (std::any_of(source_vcs.begin(), source_vcs.end(),
                    [](const auto &entry) { return entry.second != 0; }) &&
        !Core::get_bool(mo, "supports_multi_vc_observation"))
        throw std::runtime_error("SUE_ONLINE_MULTI_VC_BACKEND_REQUIRED");
    if (std::any_of(qos_vcs_.begin(), qos_vcs_.end(),
                    [](const auto &entry) { return entry.second != 0; }) &&
        !Core::get_bool(mo, "supports_multi_vc_observation"))
        throw std::runtime_error("SUE_ONLINE_MULTI_VC_BACKEND_REQUIRED");
    const auto ports_text = parameter("online_ports_per_endpoint");
    if (!ports_text.empty() && ports_text != "1" && ports_text != "2")
        throw std::runtime_error("SUE_ONLINE_PORT_COUNT_UNSUPPORTED");
    const uint64_t ports = ports_text == "2" ? 2 : 1;
    if (ports == 2 &&
        (identity != "transaction_v1" || !Core::get_bool(mo, "supports_dual_port_observation")))
        throw std::runtime_error("SUE_ONLINE_DUAL_PORT_BACKEND_REQUIRED");
    const uint64_t planes = parameter("online_switch_planes") == "2" ? 2 : 1;
    std::vector<std::string> switches;
    std::map<std::string, uint64_t> source_planes;
    if (planes == 2) {
        if (ports != 2 || identity != "transaction_v1" ||
            !Core::get_bool(mo, "supports_dual_switch_planes"))
            throw std::runtime_error("SUE_DUAL_PLANE_BACKEND_REQUIRED");
        const auto encoded = parameter("online_plane_switches");
        if (encoded.empty() || encoded.size() > 4096)
            throw std::runtime_error("SUE_PLANE_SWITCH_MAPPING_INVALID");
        const auto doc = Core::JsonParser(encoded).parse();
        if (!doc.is_array() || doc.as_array().size() != 2)
            throw std::runtime_error("SUE_PLANE_SWITCH_MAPPING_INVALID");
        for (const auto &item : doc.as_array()) {
            if (!item.is_string() ||
                std::find(switches.begin(), switches.end(), item.as_string()) != switches.end() ||
                std::find(domain_.member_devices.begin(), domain_.member_devices.end(),
                          item.as_string()) == domain_.member_devices.end() ||
                std::none_of(
                    topology_.devices.begin(), topology_.devices.end(), [&](const auto &d) {
                        return d.device_id == item.as_string() && d.device_type == "SWITCH";
                    }))
                throw std::runtime_error("SUE_PLANE_SWITCH_MAPPING_INVALID");
            switches.push_back(item.as_string());
        }
        const auto text = parameter("online_source_planes");
        if (!text.empty()) {
            if (text.size() > 4096)
                throw std::runtime_error("SUE_SOURCE_PLANE_POLICY_INVALID");
            const auto policy = Core::JsonParser(text).parse();
            if (!policy.is_object())
                throw std::runtime_error("SUE_SOURCE_PLANE_POLICY_INVALID");
            for (const auto &[source, value] : policy.as_object()) {
                if (std::find(endpoints_.begin(), endpoints_.end(), source) == endpoints_.end() ||
                    !value.is_number())
                    throw std::runtime_error("SUE_SOURCE_PLANE_POLICY_INVALID");
                const auto n = value.as_number();
                if (!std::isfinite(n) || n < 0 || n > 1 || n != std::floor(n))
                    throw std::runtime_error("SUE_SOURCE_PLANE_POLICY_INVALID");
                source_planes.emplace(source, static_cast<uint64_t>(n));
            }
        }
    }
    std::map<std::string, uint64_t> budget;
    const auto budget_text = parameter("online_resource_budget");
    if (ports == 2 && budget_text.empty())
        throw std::runtime_error("SUE_ONLINE_DUAL_PORT_BUDGET_REQUIRED");
    if (!budget_text.empty() && !Core::get_bool(mo, "supports_dual_port_observation") &&
        !Core::get_bool(mo, "supports_port_credit_observation"))
        throw std::runtime_error("SUE_ONLINE_BUDGET_OBSERVATION_BACKEND_REQUIRED");
    if (!budget_text.empty() && !Core::get_bool(mo, "supports_online_credit_drain"))
        throw std::runtime_error("SUE_ONLINE_CREDIT_DRAIN_BACKEND_REQUIRED");
    if (!budget_text.empty()) {
        const std::set<std::string> keys = {"link_credits", "switch_credits", "vc_queue_bytes",
                                            "processing_queue_bytes", "destination_queue_bytes"};
        const auto doc = Core::JsonParser(budget_text).parse();
        if (!doc.is_object() || doc.as_object().size() != keys.size())
            throw std::runtime_error("SUE_ONLINE_RESOURCE_BUDGET_INVALID");
        for (const auto &[key, value] : doc.as_object()) {
            if (!keys.count(key) || !value.is_number())
                throw std::runtime_error("SUE_ONLINE_RESOURCE_BUDGET_INVALID");
            const auto n = value.as_number();
            if (!std::isfinite(n) || n <= 0 || n > 4194304 || n != std::floor(n))
                throw std::runtime_error("SUE_ONLINE_RESOURCE_BUDGET_INVALID");
            const auto count = static_cast<uint64_t>(n);
            if (key.find("bytes") != std::string::npos && (count < 4096 || count % 256))
                throw std::runtime_error("SUE_ONLINE_RESOURCE_BUDGET_INVALID");
            budget.emplace(key, count);
        }
    }
    const auto &files = mo.at("files_sha256").as_object();
    if (!files.count(binary))
        throw std::runtime_error("SUE_ONLINE_BACKEND_NOT_PINNED");
    for (const auto &[name, digest] : files)
        if (!digest.is_string() || Core::sha256_file(name) != digest.as_string())
            throw std::runtime_error("SUE_ONLINE_BACKEND_DIGEST_MISMATCH");
    // Every parallel physical access link must be represented and explicitly
    // assigned to its native zero-based port. No implicit aggregate bandwidth.
    double rate = 0, delay = -1;
    std::string hub;
    std::map<std::string, std::vector<const LinkSpec *>> access;
    std::map<std::pair<std::string, std::string>, std::vector<LinkSpec>> routes;
    double bridge_rate = 0, bridge_delay = 0;
    std::unique_ptr<SueGraphTopology> graph_topology;
    if (graph) {
        if (llr || ports != 1 || planes != 1 || budget.empty() || stage_timing || vc_gates ||
            wait_links)
            throw std::runtime_error("SUE_GRAPH_COMBINATION_UNSUPPORTED");
        graph_topology = std::make_unique<SueGraphTopology>(topology_, domain_, endpoints_);
        switches = graph_topology->switches;
        routes = graph_topology->routes;
        access = graph_topology->access;
        rate = access.at(endpoints_.front()).front()->bandwidth_gbps;
        delay = access.at(endpoints_.front()).front()->latency_us;
    } else if (chain) {
        if (endpoints_.size() != 4 || ports != 1 || planes != 1 || budget.empty())
            throw std::runtime_error("SUE_CHAIN_SCOPE_UNSUPPORTED");
        const auto doc = Core::JsonParser(parameter("online_chain_switches")).parse();
        if (!doc.is_array() || doc.as_array().size() != 2)
            throw std::runtime_error("SUE_CHAIN_SWITCH_MAPPING_INVALID");
        for (const auto &v : doc.as_array()) {
            if (!v.is_string() ||
                std::find(switches.begin(), switches.end(), v.as_string()) != switches.end() ||
                std::none_of(topology_.devices.begin(), topology_.devices.end(),
                             [&](const auto &d) {
                                 return d.device_id == v.as_string() && d.device_type == "SWITCH";
                             }) ||
                std::find(domain_.member_devices.begin(), domain_.member_devices.end(),
                          v.as_string()) == domain_.member_devices.end())
                throw std::runtime_error("SUE_CHAIN_SWITCH_MAPPING_INVALID");
            switches.push_back(v.as_string());
        }
        const LinkSpec *bridge = nullptr;
        for (const auto &link : topology_.links)
            if (link.domain_id == domain_.domain_id) {
                if (!std::isfinite(link.bandwidth_gbps) || link.bandwidth_gbps <= 0 ||
                    !std::isfinite(link.latency_us) || link.latency_us < 0)
                    throw std::runtime_error("SUE_CHAIN_LINK_INVALID");
                const auto from = std::find(endpoints_.begin(), endpoints_.end(), link.src_device),
                           to = std::find(endpoints_.begin(), endpoints_.end(), link.dst_device);
                const bool a = from != endpoints_.end(), b = to != endpoints_.end();
                if (!a && !b) {
                    if (bridge ||
                        !((link.src_device == switches[0] && link.dst_device == switches[1]) ||
                          (link.src_device == switches[1] && link.dst_device == switches[0])))
                        throw std::runtime_error("SUE_CHAIN_LINK_INVALID");
                    bridge = &link;
                    bridge_rate = link.bandwidth_gbps;
                    bridge_delay = link.latency_us;
                    continue;
                }
                if (a == b)
                    throw std::runtime_error("SUE_CHAIN_LINK_INVALID");
                const auto index = static_cast<size_t>((a ? from : to) - endpoints_.begin());
                if ((a ? link.dst_device : link.src_device) != switches[index / 2])
                    throw std::runtime_error("SUE_CHAIN_ATTACHMENT_INVALID");
                if (rate != 0.0 && (rate != link.bandwidth_gbps || delay != link.latency_us))
                    throw std::runtime_error("SUE_CHAIN_ACCESS_REGIME_INVALID");
                rate = link.bandwidth_gbps;
                delay = link.latency_us;
                access[endpoints_[index]].push_back(&link);
            }
        if (!bridge || access.size() != 4 || bridge_rate > 1000000 ||
            bridge_delay * 1000 != std::floor(bridge_delay * 1000))
            throw std::runtime_error("SUE_CHAIN_LINK_INVALID");
        for (size_t src = 0; src < 4; ++src)
            for (size_t dst = 0; dst < 4; ++dst)
                if (src != dst) {
                    if (access.at(endpoints_[src]).size() != 1 ||
                        access.at(endpoints_[dst]).size() != 1)
                        throw std::runtime_error("SUE_CHAIN_ATTACHMENT_INVALID");
                    auto &route = routes[{endpoints_[src], endpoints_[dst]}];
                    route.push_back(*access.at(endpoints_[src]).front());
                    if (src / 2 != dst / 2)
                        route.push_back(*bridge);
                    route.push_back(*access.at(endpoints_[dst]).front());
                }
    } else {
        for (const auto &l : topology_.links)
            if (l.domain_id == domain_.domain_id) {
                const bool a = std::find(endpoints_.begin(), endpoints_.end(), l.src_device) !=
                               endpoints_.end(),
                           b = std::find(endpoints_.begin(), endpoints_.end(), l.dst_device) !=
                               endpoints_.end();
                if (a == b || !std::isfinite(l.bandwidth_gbps) || l.bandwidth_gbps <= 0 ||
                    !std::isfinite(l.latency_us) || l.latency_us < 0)
                    throw std::runtime_error("SUE_ONLINE_STAR_REQUIRED");
                const auto endpoint = a ? l.src_device : l.dst_device,
                           h = a ? l.dst_device : l.src_device;
                if (rate != 0.0 && (rate != l.bandwidth_gbps || delay != l.latency_us ||
                                    (planes == 1 && hub != h)))
                    throw std::runtime_error("SUE_ONLINE_HOMOGENEOUS_STAR_REQUIRED");
                if (planes == 2 && std::find(switches.begin(), switches.end(), h) == switches.end())
                    throw std::runtime_error("SUE_PLANE_LINK_SWITCH_MISMATCH");
                access[endpoint].push_back(&l);
                rate = l.bandwidth_gbps;
                delay = l.latency_us;
                hub = h;
            }
    }
    if (access.size() != endpoints_.size() || delay * 1000 != std::floor(delay * 1000) ||
        rate > 1000000)
        throw std::runtime_error("SUE_ONLINE_LINK_SCOPE_INVALID");
    for (const auto &endpoint : endpoints_)
        if (access.at(endpoint).size() != ports)
            throw std::runtime_error("SUE_ONLINE_PORT_LINK_COUNT_MISMATCH");
    std::map<std::string, std::vector<std::string>> port_links;
    const auto links_text = parameter("online_port_links");
    if (ports == 2 && links_text.empty())
        throw std::runtime_error("SUE_ONLINE_PORT_LINK_MAPPING_REQUIRED");
    if (links_text.empty())
        for (const auto &endpoint : endpoints_)
            port_links[endpoint] = {access.at(endpoint).front()->link_id};
    else {
        const auto doc = Core::JsonParser(links_text).parse();
        std::set<std::string> used;
        if (!doc.is_object() || doc.as_object().size() != endpoints_.size())
            throw std::runtime_error("SUE_ONLINE_PORT_LINK_MAPPING_INVALID");
        for (const auto &endpoint : endpoints_) {
            const auto found = doc.as_object().find(endpoint);
            if (found == doc.as_object().end() || !found->second.is_array() ||
                found->second.as_array().size() != ports)
                throw std::runtime_error("SUE_ONLINE_PORT_LINK_MAPPING_INVALID");
            for (const auto &v : found->second.as_array()) {
                if (!v.is_string() || v.as_string().empty() || !used.insert(v.as_string()).second ||
                    std::none_of(access.at(endpoint).begin(), access.at(endpoint).end(),
                                 [&](const auto *link) { return link->link_id == v.as_string(); }))
                    throw std::runtime_error("SUE_ONLINE_PORT_LINK_MAPPING_INVALID");
                if (planes == 2) {
                    const auto link =
                        std::find_if(access.at(endpoint).begin(), access.at(endpoint).end(),
                                     [&](const auto *l) { return l->link_id == v.as_string(); });
                    const auto &l = **link;
                    const auto &h = l.src_device == endpoint ? l.dst_device : l.src_device;
                    if (h != switches.at(port_links[endpoint].size()))
                        throw std::runtime_error("SUE_PLANE_LINK_SWITCH_MISMATCH");
                }
                port_links[endpoint].push_back(v.as_string());
            }
        }
    }
    if (stream) {
        if (ports != planes || budget.empty() || endpoints_.size() > 4 ||
            std::any_of(source_vcs.begin(), source_vcs.end(),
                        [](const auto &x) { return x.second > 1; }) ||
            std::any_of(qos_vcs_.begin(), qos_vcs_.end(),
                        [](const auto &x) { return x.second > 1; }))
            throw std::runtime_error("SUE_LLR_STREAM_SCOPE_UNSUPPORTED");
    }
    if (llr &&
        ((stream ? rate != 200.0 / static_cast<double>(planes) : rate != 200) || delay != .01))
        throw std::runtime_error("SUE_LLR_LINK_REGIME_UNSUPPORTED");
    auto state = std::make_shared<OnlineState>();
    // Only a separately sealed, explicit large graph may widen the driver guards.
    const auto budget_contract = Core::get_string(mo, "graph_session_contract");
    const bool large_graph = !budget_contract.empty();
    if (large_graph) {
        if (!graph || budget_contract != "graph_16k_16mib_900us_v1" ||
            identity != "transaction_v1" || !mo.count("max_online_flows"))
            throw std::runtime_error("SUE_ONLINE_GRAPH_BUDGET_CONTRACT_INVALID");
        state->byte_limit = 16777216;
        state->submit_limit_ps = 900000000;
        state->native_limit_ps = 1200000000;
    }
    if (now > UINT64_MAX - state->native_limit_ps)
        throw std::runtime_error("SUE_ONLINE_TIME_OVERFLOW");
    if (mo.count("max_online_flows")) {
        const auto &value = mo.at("max_online_flows");
        if (!value.is_number() || value.as_number() < 64 ||
            value.as_number() > (large_graph ? 16384 : 4096) ||
            value.as_number() != std::floor(value.as_number()))
            throw std::runtime_error("SUE_ONLINE_FLOW_LIMIT_INVALID");
        state->flow_limit = static_cast<uint64_t>(value.as_number());
    }
    state->graph = graph;
    const auto frontier = Core::get_string(mo, "native_frontier_contract");
    if (!frontier.empty() && (!graph || frontier != "next_event_ns_v1"))
        throw std::runtime_error("SUE_ONLINE_FRONTIER_CONTRACT_INVALID");
    state->next_event_hint = !frontier.empty();
    state->chain = chain;
    state->routes = std::move(routes);
    state->llr_mode = llr;
    state->llr_stream = stream;
    state->llr_budget_ps = llr ? native_llr_.at("budget_ns") * 1000 : 0;
    state->origin = now;
    state->planes = planes;
    state->switches = std::move(switches);
    state->source_planes = std::move(source_planes);
    state->source_vcs = std::move(source_vcs);
    state->ports = ports;
    state->hub = hub;
    state->port_links = std::move(port_links);
    state->declared_budget = budget;
    state->drain_enabled = !budget.empty();
    std::filesystem::create_directories(parameter("work_directory"));
    std::string pattern = parameter("work_directory") + "/online-XXXXXX";
    std::vector<char> path(pattern.begin(), pattern.end());
    path.push_back(0);
    const auto made = mkdtemp(path.data());
    if (!made)
        throw std::runtime_error("SUE_ONLINE_DIRECTORY_FAILED");
    state->directory = made;
    if (graph_topology)
        graph_topology->write(state->directory + "/graph.txt", endpoints_.size());
    const auto csv = state->directory + "/empty.csv";
    {
        std::ofstream f(csv);
        f << "timestamp,sourceXpuId,destXpuId,sueId,suePort,vcId,dataRate,totalBytes\n";
    }
    std::vector<std::string> args = {binary,
                                     "--nXpus=" + std::to_string(endpoints_.size()),
                                     "--portsPerXpu=" + std::to_string(ports),
                                     "--portsPerSue=" + std::to_string(planes == 2 ? 1 : ports),
                                     "--enableFineGrainedMode=1",
                                     "--fineGrainedConfigFile=" + csv,
                                     large_graph ? "--simulationTime=0.0012" : "--simulationTime=0.0002",
                                     "--serverStart=0",
                                     "--clientStart=0.000001",
                                     "--clientStopOffset=0",
                                     "--serverStopOffset=0",
                                     "--threadStartInterval=0",
                                     "--LinkDataRate=" + std::to_string(rate) + "Gbps",
                                     "--ProcessingRate=" + std::to_string(rate) + "Gbps",
                                     "--LinkDelay=" + std::to_string(uint64_t(delay * 1000)) + "ns",
                                     "--errorRate=0",
                                     "--transactionSize=256",
                                     "--StatLoggingEnabled=0"};
    if (llr) {
        for (const auto &option : std::vector<std::string>{
                 "--EnableLLR=" + std::to_string(native_llr_.at("enabled")),
                 "--LlrTimeout=" + std::to_string(native_llr_.at("timeout_ns")) + "ns",
                 "--LlrWindowSize=" + std::to_string(stream ? 2 : 4), "--LlrProtectCbfcUpdates=0",
                 "--ErrorModelApplyToControlPackets=1", "--ErrorModelApplyToSyncPackets=0",
                 "--AckAddHeaderDelay=10ns", "--AckProcessDelay=10ns"})
            args.push_back(option);
    }
    if (!budget.empty()) {
        for (const auto &[key, option] : std::map<std::string, std::string>{
                 {"link_credits", "LinkCredits"}, {"switch_credits", "SwitchCredits"}})
            args.push_back("--" + option + "=" + std::to_string(budget.at(key)));
        for (const auto &[key, option] :
             std::map<std::string, std::string>{{"vc_queue_bytes", "VcQueueMaxKB"},
                                                {"processing_queue_bytes", "ProcessingQueueMaxKB"},
                                                {"destination_queue_bytes", "DestQueueMaxKB"}})
            args.push_back("--" + option + "=" + std::to_string(double(budget.at(key)) / 1024));
    }
    if (stream)
        args.push_back("--maxBurstSize=512");
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair))
        throw std::runtime_error("SUE_ONLINE_SOCKET_FAILED");
    state->fd = pair[0];
    state->pid = fork();
    if (state->pid < 0) {
        close(pair[1]);
        throw std::runtime_error("SUE_ONLINE_FORK_FAILED");
    }
    if (!state->pid) {
        close(pair[0]);
        dup2(pair[1], STDIN_FILENO);
        dup2(pair[1], STDOUT_FILENO);
        close(pair[1]);
        const auto error = state->directory + "/native.stderr";
        int err = open(error.c_str(), O_CREAT | O_WRONLY, 0600);
        if (err >= 0) {
            dup2(err, STDERR_FILENO);
            close(err);
        }
        if (chdir(state->directory.c_str()) != 0)
            _exit(126);
        if (wait_links)
            setenv("TILESIM_SUE_WAIT_LINKS", "1", 1);
        else
            unsetenv("TILESIM_SUE_WAIT_LINKS");
        if (vc_gates)
            setenv("TILESIM_SUE_VC_GATES", "1", 1);
        else
            unsetenv("TILESIM_SUE_VC_GATES");
        if (stage_timing)
            setenv("TILESIM_SUE_STAGE_TIMING", "1", 1);
        else
            unsetenv("TILESIM_SUE_STAGE_TIMING");
        if (native_llr_.count("chain")) {
            setenv("TILESIM_SUE_LLR_FAULT_DIRECTION",
                   std::to_string(native_llr_.at("fault_direction")).c_str(), 1);
            setenv("TILESIM_SUE_LLR_FAULT_VC", std::to_string(native_llr_.at("fault_vc")).c_str(),
                   1);
        }
        if (graph) {
            setenv("TILESIM_SUE_GRAPH_FILE", (state->directory + "/graph.txt").c_str(), 1);
            setenv("TILESIM_SUE_GRAPH_SWITCHES", std::to_string(state->switches.size()).c_str(), 1);
        } else {
            unsetenv("TILESIM_SUE_GRAPH_FILE");
            unsetenv("TILESIM_SUE_GRAPH_SWITCHES");
        }
        if (chain && !graph) {
            setenv("TILESIM_SUE_CHAIN_RATE_GBPS", std::to_string(bridge_rate).c_str(), 1);
            setenv("TILESIM_SUE_CHAIN_DELAY_NS",
                   std::to_string(static_cast<uint64_t>(bridge_delay * 1000)).c_str(), 1);
        }
        if (stream)
            setenv("TILESIM_SUE_LLR_ACK_ORDINAL",
                   std::to_string(native_llr_.count("ack_drop_ordinal")
                                      ? native_llr_.at("ack_drop_ordinal")
                                      : 1)
                       .c_str(),
                   1);
        if (llr) {
            setenv("TILESIM_SUE_LLR_DATA_DROPS",
                   std::to_string(native_llr_.at("data_drop_count")).c_str(), 1);
            setenv("TILESIM_SUE_LLR_ACK_DROPS",
                   std::to_string(native_llr_.at("ack_drop_count")).c_str(), 1);
        }
        setenv("TILESIM_SUE_RX_RECEIPT", (state->directory + "/receives.csv").c_str(), 1);
        setenv("TILESIM_SUE_VC_RECEIPT", (state->directory + "/vc-states.csv").c_str(), 1);
        setenv("TILESIM_SUE_PORT_RECEIPT", (state->directory + "/port-states.csv").c_str(), 1);
        setenv("TILESIM_SUE_CREDIT_LEDGER", (state->directory + "/credit-ledger.csv").c_str(), 1);
        setenv("TILESIM_SUE_TX_RECEIPT", (state->directory + "/transmits.csv").c_str(), 1);
        std::vector<char *> argv;
        argv.reserve(args.size() + 1);
        for (auto &arg : args)
            argv.push_back(arg.data());
        argv.push_back(nullptr);
        execv(binary.c_str(), argv.data());
        _exit(127);
    }
    close(pair[1]);
    state->reply("READY");
    if (graph_topology)
        graph_topology->verify_native(state->directory + "/native-topology.csv");
    if (llr && state->llr_enabled != native_llr_.at("enabled"))
        throw std::runtime_error("SUE_LLR_NATIVE_CONFIGURATION_MISMATCH");
    state->receipts.open(state->directory + "/receives.csv");
    std::string header;
    std::getline(state->receipts, header);
    if (header != std::string(parameter("byte_identity") == "transaction_v1"
                                  ? "time_ps,destination,payload_bytes,source,vc,transactions"
                                  : "time_ps,destination,payload_bytes,source,vc") +
                      (ports == 2 ? ",source_port,destination_port" : ""))
        throw std::runtime_error("SUE_ONLINE_RECEIPT_HEADER_INVALID");
    if (stream) {
        state->flow_acks.open(state->directory + "/flow-acks.csv");
        std::getline(state->flow_acks, header);
        if (header != "time_ps,flow_id,delivered_transactions,expected_transactions,pending_frames,"
                      "covered_transactions,ready,retry_mentions,global_outstanding")
            throw std::runtime_error("SUE_LLR_FLOW_ACK_HEADER_INVALID");
    }
    if (stage_timing) {
        state->timing = std::make_unique<SueStageTiming>();
        state->timing->open(state->directory);
    }
    if (vc_gates) {
        state->gates = std::make_unique<SueVcGates>();
        state->gates->open(state->directory);
    }
    if (wait_links) {
        state->wait_links = std::make_unique<SueWaitLinks>();
        state->wait_links->open(state->directory);
    }
    online_ = state;
}
FlowDesFabricModule::AsyncUpdate SueFabricModule::submit_async(const TransferRequest &request,
                                                               SimTime now) {
    const auto invalid = preflight_transfer(request);
    if (!invalid.empty())
        throw std::runtime_error(invalid);
    start_online(now);
    auto &s = *online_;
    if (!s.valid)
        throw std::runtime_error("SUE_ONLINE_STATE_FAILED");
    if (now < s.origin || now - s.origin > s.submit_limit_ps || request.phase_id.empty() ||
        s.seen.count(request.phase_id) ||
        s.seen.size() >= (parameter("byte_identity") == "transaction_v1" ? s.flow_limit : 16u) ||
        s.total + request.message_bytes > s.byte_limit)
        throw std::runtime_error("SUE_ONLINE_SUBMIT_SCOPE_INVALID");
    if (s.llr_mode && !s.llr_stream && !s.seen.empty())
        throw std::runtime_error("SUE_LLR_SINGLE_FLOW_REQUIRED");
    if (s.llr_stream && s.seen.size() >= 16)
        throw std::runtime_error("SUE_LLR_STREAM_FLOW_BUDGET");
    // Untagged receives require a unique active key; transaction mode binds
    // every actual received 256-byte payload to its immutable flow and sequence.
    for (const auto &[id, p] : s.active) {
        (void)id;
        if (parameter("byte_identity") != "transaction_v1" &&
            p.request.src_endpoints == request.src_endpoints &&
            p.request.dst_endpoints == request.dst_endpoints)
            throw std::runtime_error("SUE_ONLINE_ACTIVE_KEY_AMBIGUOUS");
    }
    const auto native_bytes = (request.message_bytes + 255) / 256 * 256;
    if (s.native_total + native_bytes > s.byte_limit)
        throw std::runtime_error("SUE_ONLINE_NATIVE_BYTE_BUDGET");
    const auto offset = now - s.origin;
    const auto release = s.origin + (offset / 1000 + (offset % 1000 != 0)) * 1000;
    s.drain_completed = false;
    s.seen.insert(request.phase_id);
    s.total += request.message_bytes;
    s.native_total += native_bytes;
    s.active.emplace(request.phase_id,
                     OnlineState::Pending{
                         request,
                         now,
                         release,
                         0,
                         false,
                         {},
                         0,
                         {},
                         !qos_vcs_.empty() ? qos_vcs_.at(request.qos_class)
                                           : (s.source_vcs.count(request.src_endpoints.front())
                                                  ? s.source_vcs.at(request.src_endpoints.front())
                                                  : 0),
                         {},
                         {},
                         {}});
    s.active.at(request.phase_id).plane = s.source_planes.count(request.src_endpoints.front())
                                              ? s.source_planes.at(request.src_endpoints.front())
                                              : 0;
    return online_update(now);
}
FlowDesFabricModule::AsyncUpdate SueFabricModule::advance_async(uint64_t epoch, SimTime now) {
    if (!online_)
        throw std::runtime_error("SUE_ONLINE_NOT_STARTED");
    if (epoch != online_->epoch) {
        FlowDesFabricModule::AsyncUpdate stale;
        stale.progress.stale = true;
        return stale;
    }
    auto &s = *online_;
    // Preserve every host wake (including its ID and same-time tie break). Until
    // the next ns-3 timestamp, a polling tick with no pending injection cannot
    // change the fabric. A real host submission always enters online_update.
    if (s.valid && s.next_event_hint && now >= s.origin &&
        now - s.origin < s.native_limit_ps - 1000000) {
        const auto target = 1000000 + (now - s.origin) / 1000 * 1000;
        if (target > s.native_ps && s.next_event_ns > target / 1000 &&
            std::none_of(s.active.begin(), s.active.end(), [&](const auto &entry) {
                return !entry.second.injected && entry.second.release <= now;
            })) {
            FlowDesFabricModule::AsyncUpdate idle;
            idle.progress.epoch = ++s.epoch;
            idle.progress.wake_ps = s.origin + (target - 1000000) + 1000;
            return idle;
        }
    }
    return online_update(now);
}
FlowDesFabricModule::AsyncUpdate SueFabricModule::online_update(SimTime now) {
    auto &s = *online_;
    FlowDesFabricModule::AsyncUpdate update;
    try {
        if (!s.valid || now < s.origin || now - s.origin > s.native_limit_ps - 1000000)
            throw std::runtime_error("SUE_ONLINE_TIME_BUDGET");
        if (s.llr_mode && now - s.origin > s.llr_budget_ps)
            throw std::runtime_error("SUE_LLR_RECOVERY_BUDGET_EXHAUSTED");
        const auto target = 1000000 + (now - s.origin) / 1000 * 1000;
        if (target < s.native_ps)
            throw std::runtime_error("SUE_ONLINE_TIME_REVERSED");
        if (target > s.native_ps) {
            s.send("step " + std::to_string(target / 1000));
            s.reply("STEPPED");
            ++s.steps;
            if (s.native_ps != target)
                throw std::runtime_error("SUE_ONLINE_FRONTIER_MISMATCH");
        }
        if (s.timing)
            s.timing->read(s.native_ps, s.native_phases);
        if (s.gates)
            s.gates->read(s.native_ps);
        if (s.wait_links)
            s.wait_links->read(s.native_ps);
        // Read only rows produced through this native frontier; no future label.
        s.receipts.clear();
        std::string line;
        while (std::getline(s.receipts, line)) {
            std::replace(line.begin(), line.end(), ',', ' ');
            std::istringstream row(line);
            uint64_t at = 0, dst = 0, bytes = 0, src = 0, vc = 0, source_port = 0,
                     destination_port = 0;
            std::string extra;
            std::string transactions;
            const bool tagged = parameter("byte_identity") == "transaction_v1";
            if (!(row >> at >> dst >> bytes >> src >> vc) || (tagged && !(row >> transactions)) ||
                (s.ports == 2 && !(row >> source_port >> destination_port)) || row >> extra ||
                src >= endpoints_.size() || dst >= endpoints_.size() ||
                (tagged ? vc >= 4 : vc != 0) || !bytes || at > s.native_ps || at < 1000000)
                throw std::runtime_error("SUE_ONLINE_RECEIPT_INVALID");
            if (source_port >= s.ports || destination_port >= s.ports ||
                source_port != destination_port)
                throw std::runtime_error("SUE_ONLINE_PHYSICAL_PORT_MISMATCH");
            std::vector<std::pair<uint64_t, uint64_t>> identities;
            if (tagged) {
                if (bytes % 256)
                    throw std::runtime_error("SUE_ONLINE_TAG_BYTES_INVALID");
                std::istringstream tags(transactions);
                std::string tag;
                while (std::getline(tags, tag, ';')) {
                    auto colon = tag.find(':');
                    if (colon == std::string::npos ||
                        tag.find_first_not_of("0123456789:") != std::string::npos ||
                        tag.find(':', colon + 1) != std::string::npos)
                        throw std::runtime_error("SUE_ONLINE_TAG_INVALID");
                    identities.emplace_back(std::stoull(tag.substr(0, colon)),
                                            std::stoull(tag.substr(colon + 1)));
                }
                if (identities.size() != bytes / 256)
                    throw std::runtime_error("SUE_ONLINE_TAG_COUNT_INVALID");
            }
            const auto deliver = [&](auto found, uint64_t part) {
                if (found == s.active.end() || !found->second.injected)
                    throw std::runtime_error("SUE_ONLINE_BYTE_IDENTITY_INVALID");
                auto &pending = found->second;
                if (s.planes == 2 &&
                    (source_port != pending.plane || destination_port != pending.plane))
                    throw std::runtime_error("SUE_ONLINE_SWITCH_PLANE_IDENTITY_MISMATCH");
                if (pending.vc != vc)
                    throw std::runtime_error("SUE_ONLINE_VC_IDENTITY_MISMATCH");
                s.received_by_vc[vc] += part;
                s.bytes_by_port[destination_port] += part;
                pending.bytes_by_port[destination_port] += part;
                if (pending.request.src_endpoints.front() != endpoints_[src] ||
                    pending.request.dst_endpoints.front() != endpoints_[dst] || !part ||
                    part > pending.request.message_bytes - pending.received)
                    throw std::runtime_error("SUE_ONLINE_BYTE_IDENTITY_INVALID");
                pending.received += part;
                s.received += part;
                if (s.chain) {
                    const auto &route = s.routes.at({pending.request.src_endpoints.front(),
                                                     pending.request.dst_endpoints.front()});
                    std::string node = pending.request.src_endpoints.front();
                    for (const auto &link : route) {
                        const auto next =
                            link.src_device == node ? link.dst_device : link.src_device;
                        pending.physical_links[link.link_id] = {node, next};
                        pending.link_logical_bytes[link.link_id] += part;
                        node = next;
                    }
                    if (node != pending.request.dst_endpoints.front())
                        throw std::runtime_error("SUE_CHAIN_ROUTE_DISCONTINUOUS");
                    pending.events.push_back({FabricEventKind::ServiceComplete, found->first,
                                              route.back().link_id, endpoints_[dst],
                                              s.origin + at - 1000000, 0});
                } else if (s.ports == 2) {
                    const auto &from = s.port_links.at(endpoints_[src]).at(source_port);
                    const auto &to = s.port_links.at(endpoints_[dst]).at(destination_port);
                    const auto &physical_hub = s.planes == 2 ? s.switches.at(pending.plane) : s.hub;
                    pending.physical_links[from] = {endpoints_[src], physical_hub};
                    pending.physical_links[to] = {physical_hub, endpoints_[dst]};
                    pending.link_logical_bytes[from] += part;
                    pending.link_logical_bytes[to] += part;
                    pending.events.push_back(
                        {FabricEventKind::ServiceComplete, found->first, to,
                         endpoints_[dst] + "::port" + std::to_string(destination_port),
                         s.origin + at - 1000000, 0});
                } else
                    pending.events.push_back({FabricEventKind::ServiceComplete, found->first,
                                              "sue::destination", endpoints_[dst],
                                              s.origin + at - 1000000, 0});
                if (pending.received != pending.request.message_bytes)
                    return false;
                TransferResult result;
                result.start_time_ps = pending.submitted;
                result.finish_time_ps = s.origin + at - 1000000;
                if (result.finish_time_ps != now)
                    throw std::runtime_error("SUE_ONLINE_COMPLETION_IN_PAST");
                s.last_payload_global_ps =
                    std::max(s.last_payload_global_ps, result.finish_time_ps);
                result.queue_delay_ps = pending.release - pending.submitted;
                result.service_delay_ps = result.finish_time_ps - pending.release;
                result.actual_path = {pending.request.src_endpoints.front()};
                if (s.chain) {
                    std::string node = pending.request.src_endpoints.front();
                    const auto &route = s.routes.at({node, pending.request.dst_endpoints.front()});
                    for (size_t n = 0; n + 1 < route.size(); ++n) {
                        node =
                            route[n].src_device == node ? route[n].dst_device : route[n].src_device;
                        result.actual_path.push_back(node);
                    }
                } else if (s.planes == 2)
                    result.actual_path.push_back(s.switches.at(pending.plane));
                else
                    for (const auto &member : domain_.member_devices)
                        if (std::find(endpoints_.begin(), endpoints_.end(), member) ==
                            endpoints_.end())
                            result.actual_path.push_back(member);
                result.actual_path.push_back(pending.request.dst_endpoints.front());
                result.execution_events = std::move(pending.events);
                if (!s.llr_mode)
                    result.execution_events.push_back({FabricEventKind::TransferComplete,
                                                       found->first, "sue::destination",
                                                       endpoints_[dst], result.finish_time_ps, 0});
                result.link_endpoints = std::move(pending.physical_links);
                for (const auto &[link, count] : pending.link_logical_bytes)
                    result.resource_usage["native_physical_link_logical_bytes::" + link] =
                        double(count);
                if (s.planes == 2) {
                    result.resource_usage["native_switch_plane"] = double(pending.plane);
                    result.resource_usage["native_switch_count"] = 2;
                }
                if (s.chain) {
                    result.resource_usage[s.graph ? "native_declared_graph"
                                                  : "native_two_switch_chain"] = 1;
                    result.resource_usage["native_physical_hops"] =
                        double(result.actual_path.size() - 1);
                }
                result.resource_usage["native_port_count"] = double(s.ports);
                for (const auto &[port, count] : pending.bytes_by_port)
                    result.resource_usage["native_port_" + std::to_string(port) + "_bytes"] =
                        double(count);
                if (!qos_vcs_.empty())
                    result.resource_usage["native_qos_classification_applied"] = 1;
                result.resource_usage["native_virtual_channel"] = double(pending.vc);
                result.resource_usage["native_sue_persistent"] = 1;
                result.resource_usage["queue_breakdown_observed"] = 0;
                if (s.llr_mode) {
                    result.resource_usage["native_llr_payload_delivery_offset_ps"] =
                        double(result.finish_time_ps - s.origin);
                    if (s.llr_stream) {
                        if (s.chain) {
                            result.resource_usage["native_llr_route_confirmed"] = 1;
                            result.resource_usage["native_llr_route_hops"] =
                                double(result.actual_path.size() - 1);
                        }
                        s.reliable_flows.emplace(found->first, std::move(result));
                    } else {
                        s.reliable_phase = found->first;
                        s.reliable_result = std::move(result);
                    }
                    return false;
                }
                stats_.total_queue_delay_us += double(result.queue_delay_ps) / 1e6;
                stats_.total_bytes += static_cast<std::uint64_t>(pending.request.message_bytes);
                stats_.total_runtime_us +=
                    double(result.finish_time_ps - result.start_time_ps) / 1e6;
                ++stats_.transfers_executed;
                update.completed.emplace_back(found->first, std::move(result));
                s.active.erase(found);
                return true;
            };
            if (tagged) {
                for (const auto &identity : identities) {
                    const auto name = s.native_phases.find(identity.first);
                    if (name == s.native_phases.end())
                        throw std::runtime_error("SUE_ONLINE_TRANSACTION_FLOW_UNKNOWN");
                    auto found = s.active.find(name->second);
                    if (found == s.active.end() ||
                        identity.second >= (found->second.request.message_bytes + 255) / 256 ||
                        !found->second.received_transactions.insert(identity.second).second)
                        throw std::runtime_error("SUE_ONLINE_TRANSACTION_DUPLICATE_OR_RANGE");
                    found->second.last_transaction = identity.second;
                    ++s.verified_transactions;
                    s.native_received += 256;
                    deliver(found, std::min<size_t>(256, found->second.request.message_bytes -
                                                             identity.second * 256));
                }
            } else {
                s.native_received += bytes;
                auto &queue = s.byte_order[{endpoints_[src], endpoints_[dst]}];
                uint64_t remaining = bytes;
                while (remaining) {
                    if (queue.empty())
                        throw std::runtime_error("SUE_ONLINE_BYTE_IDENTITY_INVALID");
                    auto found = s.active.find(queue.front());
                    if (found == s.active.end())
                        throw std::runtime_error("SUE_ONLINE_BYTE_IDENTITY_INVALID");
                    const auto part = std::min<uint64_t>(
                        remaining, found->second.request.message_bytes - found->second.received);
                    remaining -= part;
                    if (deliver(found, part))
                        queue.pop_front();
                }
            }
        }
        if (s.llr_stream) {
            s.flow_acks.clear();
            while (std::getline(s.flow_acks, line)) {
                std::replace(line.begin(), line.end(), ',', ' ');
                std::istringstream row(line);
                std::string extra;
                uint64_t at = 0, id = 0, delivered = 0, expected = 0, pending = 0, covered = 0,
                         ready = 0, retries = 0, global = 0;
                if (!(row >> at >> id >> delivered >> expected >> pending >> covered >> ready >>
                      retries >> global) ||
                    row >> extra || at > s.native_ps || at < 1000000 || ready > 1 ||
                    !s.native_phases.count(id))
                    throw std::runtime_error("SUE_LLR_FLOW_ACK_INVALID");
                const auto &phase = s.native_phases.at(id);
                auto found = s.active.find(phase);
                if (found == s.active.end())
                    continue; // Later native frontiers may repeat an already completed flow's
                              // state.
                if (expected != found->second.request.message_bytes / 256 || delivered > expected ||
                    covered > expected)
                    throw std::runtime_error("SUE_LLR_FLOW_ACK_IDENTITY_INVALID");
                if (!ready)
                    continue;
                if (delivered != expected || covered != expected || pending || at != s.native_ps ||
                    !s.reliable_flows.count(phase))
                    throw std::runtime_error("SUE_LLR_FLOW_ACK_NOT_CLOSED");
                auto result = std::move(s.reliable_flows.at(phase));
                s.reliable_flows.erase(phase);
                const auto payload = result.finish_time_ps;
                if (s.timing) {
                    std::vector<uint64_t> route;
                    for (const auto &node : result.actual_path) {
                        auto endpoint = std::find(endpoints_.begin(), endpoints_.end(), node);
                        if (endpoint != endpoints_.end())
                            route.push_back(static_cast<uint64_t>(endpoint - endpoints_.begin()));
                        else {
                            const auto sw = std::find(s.switches.begin(), s.switches.end(), node);
                            if (sw == s.switches.end())
                                throw std::runtime_error("SUE_STAGE_ROUTE_INVALID");
                            route.push_back(4 + static_cast<uint64_t>(sw - s.switches.begin()));
                        }
                    }
                    if (s.wait_links) {
                        s.wait_records.push_back(s.wait_links->compose(
                            id, found->second.last_transaction, phase, route, *s.timing, *s.gates));
                        result.resource_usage["native_wait_link_observed"] = 1;
                    }
                    if (s.gates) {
                        auto gates =
                            s.gates->compose(id, found->second.last_transaction, route, *s.timing);
                        result.resource_usage.insert(gates.values.begin(), gates.values.end());
                        s.gate_records.push_back(std::move(gates.evidence));
                    }
                    auto attribution =
                        s.timing->compose(id, phase, found->second.last_transaction, route,
                                          1000000 + found->second.release - s.origin,
                                          1000000 + payload - s.origin, s.native_ps);
                    result.resource_usage.insert(attribution.values.begin(),
                                                 attribution.values.end());
                    s.timing_records.push_back(std::move(attribution.evidence));
                }
                result.finish_time_ps = now;
                result.service_delay_ps = now - found->second.release;
                result.retransmission_count = retries;
                result.resource_usage["native_llr_acknowledged_completion"] = 1;
                result.resource_usage["native_llr_per_flow_ack"] = 1;
                result.resource_usage["native_llr_global_outstanding_at_completion"] =
                    double(global);
                result.resource_usage["native_llr_ack_wait_ps"] = double(now - payload);
                result.resource_usage["native_llr_data_retransmissions"] = double(retries);
                result.resource_usage["native_llr_retry_count_is_frame_owner_mentions"] = 1;
                result.execution_events.push_back(
                    {FabricEventKind::TransferComplete, phase, "sue::destination",
                     found->second.request.dst_endpoints.front(), now, 0});
                stats_.total_queue_delay_us += double(result.queue_delay_ps) / 1e6;
                stats_.total_bytes += static_cast<std::uint64_t>(found->second.request.message_bytes);
                stats_.total_runtime_us += double(now - result.start_time_ps) / 1e6;
                ++stats_.transfers_executed;
                s.last_reliable_global_ps = now;
                update.completed.emplace_back(phase, std::move(result));
                s.active.erase(found);
            }
        }
        if (s.llr_mode && s.reliable_result && s.llr_outstanding == 0 && s.llr_control == 0 &&
            s.llr_timers == 0 && s.llr_wire == 0) {
            auto result = std::move(*s.reliable_result);
            s.reliable_result.reset();
            const auto &pending = s.active.at(s.reliable_phase);
            result.finish_time_ps = now;
            result.service_delay_ps = now - pending.release;
            result.retransmission_count = s.llr_retransmissions;
            result.resource_usage["native_llr_acknowledged_completion"] = 1;
            result.resource_usage["native_llr_ack_wait_ps"] =
                double(now - s.last_payload_global_ps);
            result.resource_usage["native_llr_data_retransmissions"] =
                double(s.llr_retransmissions);
            result.resource_usage["native_llr_duplicate_link_receives"] = double(s.llr_duplicates);
            result.execution_events.push_back({FabricEventKind::TransferComplete, s.reliable_phase,
                                               "sue::destination",
                                               pending.request.dst_endpoints.front(), now, 0});
            stats_.total_queue_delay_us += double(result.queue_delay_ps) / 1e6;
            stats_.total_bytes += static_cast<std::uint64_t>(pending.request.message_bytes);
            stats_.total_runtime_us += double(now - result.start_time_ps) / 1e6;
            ++stats_.transfers_executed;
            s.last_reliable_global_ps = now;
            update.completed.emplace_back(s.reliable_phase, std::move(result));
            s.active.erase(s.reliable_phase);
        }
        // Injection at a representable frontier after existing same-time events.
        for (auto &[id, p] : s.active)
            if (!p.injected && p.release <= now) {
                if (s.native_ps != 1000000 + p.release - s.origin)
                    throw std::runtime_error("SUE_ONLINE_INJECTION_FRONTIER_MISMATCH");
                auto index = [&](const std::string &e) {
                    return std::find(endpoints_.begin(), endpoints_.end(), e) - endpoints_.begin();
                };
                const auto qos_evidence =
                    qos_vcs_.empty() ? std::string()
                                     : ",\"qos_class\":\"" +
                                           Core::escape_json_string(p.request.qos_class) + "\"";
                const auto plane_evidence =
                    s.planes == 2 ? ",\"plane\":" + std::to_string(p.plane) : std::string();
                s.boundaries.push_back(
                    "{\"phase_id\":\"" + Core::escape_json_string(id) + "\",\"vc\":" +
                    std::to_string(p.vc).append(qos_evidence).append(plane_evidence) +
                    ",\"at_ps\":" + std::to_string(now) + ",\"queued_bytes\":" +
                    std::to_string(s.queued) + ",\"credits\":" + std::to_string(s.credits) +
                    ",\"pending_credits\":" + std::to_string(s.pending_credits) +
                    ",\"wire_frames\":" + std::to_string(s.wire) + ",\"active_before\":" +
                    std::to_string(s.injected - stats_.transfers_executed) + "}");
                s.send(std::string((s.planes == 2 || (s.llr_stream && !s.chain)) ? "inject_plane "
                                                                                 : "inject ") +
                       std::to_string(index(p.request.src_endpoints.front())) + " " +
                       std::to_string(index(p.request.dst_endpoints.front())) + " " +
                       std::to_string(p.vc) + " " +
                       std::to_string((p.request.message_bytes + 255) / 256 * 256) +
                       ((s.planes == 2 || (s.llr_stream && !s.chain))
                            ? " " + std::to_string(p.plane)
                            : std::string()));
                s.reply("INJECTED");
                p.injected = true;
                p.native_id = s.injected + 1;
                s.native_phases.emplace(p.native_id, id);
                if (parameter("byte_identity") != "transaction_v1")
                    s.byte_order[{p.request.src_endpoints.front(), p.request.dst_endpoints.front()}]
                        .push_back(id);
                ++s.injected;
            }
        if (s.drain_enabled && s.active.empty()) {
            s.send("drain_status");
            s.reply("DRAIN_STATE");
            ++s.drain_queries;
            if (s.drain_completed)
                s.drain_native_ps = s.native_ps;
        }
        update.progress.epoch = ++s.epoch;
        if (!s.active.empty() || (s.drain_enabled && !s.drain_completed)) {
            if (target >= s.native_limit_ps)
                throw std::runtime_error("SUE_ONLINE_NATIVE_WINDOW_EXHAUSTED");
            update.progress.wake_ps = s.origin + (target - 1000000) + 1000;
        }
        return update;
    } catch (...) {
        s.valid = false;
        throw;
    }
}
void SueFabricModule::validate_online_complete() const {
    if (online_ && online_->llr_mode &&
        (online_->llr_outstanding || online_->llr_control || online_->llr_timers ||
         online_->llr_wire || online_->reliable_result || !online_->reliable_flows.empty() ||
         online_->llr_payload != (online_->llr_stream ? online_->total : 256) ||
         online_->llr_data_drops != native_llr_.at("data_drop_count") ||
         online_->llr_ack_drops != native_llr_.at("ack_drop_count")))
        throw std::runtime_error("SUE_LLR_ACK_OR_FAULT_EVIDENCE_INCOMPLETE");

    if (online_)
        for (const auto &[key, queue] : online_->byte_order) {
            (void)key;
            if (!queue.empty())
                throw std::runtime_error("SUE_ONLINE_BYTE_QUEUE_NOT_EMPTY");
        }
    if (online_ && online_->drain_enabled && !online_->drain_completed)
        throw std::runtime_error("SUE_ONLINE_DATA_CREDIT_NOT_DRAINED");
    if (online_ &&
        (!online_->valid || !online_->active.empty() || online_->received != online_->total ||
         online_->native_received != online_->native_total ||
         online_->injected != stats_.transfers_executed))
        throw std::runtime_error("SUE_ONLINE_INCOMPLETE");
}
std::string SueFabricModule::online_evidence_json() const {
    if (!online_)
        return "{}";
    const auto &s = *online_;
    std::ostringstream out;
    out << "{\"byte_identity\":\""
        << (parameter("byte_identity") == "transaction_v1" ? "transaction_v1" : "unique_active_key")
        << "\",\"mode\":\"online_step_v1\",\"native_process_launches\":1,\"history_replays\":0,"
           "\"native_steps\":"
        << s.steps << ",\"flow_limit\":" << s.flow_limit << ",\"injected\":" << s.injected
        << ",\"received_bytes\":" << s.received << ",\"native_payload_bytes\":" << s.native_received
        << ",\"padding_bytes\":" << s.native_received - s.received
        << ",\"verified_transactions\":" << s.verified_transactions
        << ",\"active\":" << s.active.size() << ",\"boundaries\":[";
    for (size_t i = 0; i < s.boundaries.size(); ++i) {
        if (i)
            out << ',';
        out << s.boundaries[i];
    }
    out << "],\"received_bytes_by_vc\":{";
    bool comma = false;
    for (const auto &[vc, bytes] : s.received_by_vc) {
        if (comma)
            out << ',';
        comma = true;
        out << '"' << vc << "\":" << bytes;
    }
    out << "},\"ports_per_endpoint\":" << s.ports << ",\"received_bytes_by_port\":{";
    comma = false;
    for (const auto &[port, count] : s.bytes_by_port) {
        if (comma)
            out << ',';
        comma = true;
        out << '"' << port << "\":" << count;
    }
    if (s.planes == 2) {
        out << "},\"switch_planes\":2,\"plane_switches\":[\""
            << Core::escape_json_string(s.switches[0]) << "\",\""
            << Core::escape_json_string(s.switches[1]) << "\"";
        out << "]";
    } else
        out << "}";
    if (s.timing) {
        out << ",\"timing_attribution\":[";
        for (size_t n = 0; n < s.timing_records.size(); ++n) {
            if (n)
                out << ',';
            out << s.timing_records[n];
        }
        out << ']';
    }
    if (s.gates) {
        out << ",\"vc_gate_attribution\":[";
        for (size_t n = 0; n < s.gate_records.size(); ++n) {
            if (n)
                out << ',';
            out << s.gate_records[n];
        }
        out << ']';
    }
    if (s.wait_links) {
        out << ",\"wait_link_attribution\":[";
        for (size_t n = 0; n < s.wait_records.size(); ++n) {
            if (n)
                out << ',';
            out << s.wait_records[n];
        }
        out << ']';
    }
    if (s.graph)
        out << ",\"native_topology\":\"declared_graph_v1\",\"native_graph_verified\":true,\"native_"
               "switch_count\":"
            << s.switches.size();
    else if (s.chain)
        out << ",\"native_topology\":\"two_switch_chain_v1\",\"native_switch_count\":2";
    if (s.llr_mode)
        out << ",\"native_llr\":{\"actual_state_contract\":\"tilesim.native_llr_state.v1\","
               "\"enabled\":"
            << s.llr_enabled << ",\"outstanding\":" << s.llr_outstanding
            << ",\"pending_control\":" << s.llr_control << ",\"resend_timers\":" << s.llr_timers
            << ",\"physical_pending\":" << s.llr_wire
            << ",\"data_retransmissions\":" << s.llr_retransmissions
            << ",\"data_drops\":" << s.llr_data_drops << ",\"ack_drops\":" << s.llr_ack_drops
            << ",\"duplicate_link_receives\":" << s.llr_duplicates
            << ",\"acknowledged_completion_ps\":" << s.last_reliable_global_ps << "}";
    out << ",\"data_credit_drain_enabled\":" << (s.drain_enabled ? "true" : "false")
        << ",\"data_credit_drained\":" << (s.drain_completed ? "true" : "false")
        << ",\"drain_native_ps\":" << s.drain_native_ps << ",\"drain_global_ps\":"
        << (s.drain_native_ps ? s.origin + s.drain_native_ps - 1000000 : 0)
        << ",\"last_payload_global_ps\":" << s.last_payload_global_ps
        << ",\"drain_queries\":" << s.drain_queries << ",\"declared_native_budget\":{";
    comma = false;
    for (const auto &[key, value] : s.declared_budget) {
        if (comma)
            out << ',';
        comma = true;
        out << '"' << key << "\":" << value;
    }
    out << "}}";
    return out.str();
}
} // namespace TileSim::Fabric
