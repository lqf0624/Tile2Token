#pragma once
#include "Core/TextSupport.h"
#include "S6_Fabric/ModularFabric.h"
#include <algorithm>
#include <cmath>
#include <deque>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>

namespace TileSim::Fabric {
// Topology adaptation only. Native SUE owns packets, switch queues and credits.
struct SueGraphTopology {
    std::vector<std::string> nodes, switches;
    std::vector<const LinkSpec *> links;
    std::map<std::string, std::vector<const LinkSpec *>> access;
    std::map<std::pair<std::string, std::string>, std::vector<LinkSpec>> routes;
    static void require(bool value, const char *message) {
        if (!value)
            throw std::runtime_error(std::string("SUE_GRAPH_INVALID: ") + message);
    }
    SueGraphTopology(const TopologySpec &topology, const DomainSpec &domain,
                     const std::vector<std::string> &endpoints)
        : nodes(endpoints) {
        for (const auto &device : topology.devices)
            if (std::find(domain.member_devices.begin(), domain.member_devices.end(),
                          device.device_id) != domain.member_devices.end() &&
                std::find(endpoints.begin(), endpoints.end(), device.device_id) ==
                    endpoints.end()) {
                require(device.device_type == "SWITCH", "intermediate node must be a switch");
                switches.push_back(device.device_id);
                nodes.push_back(device.device_id);
            }
        require(!switches.empty() && switches.size() <= 32 &&
                    nodes.size() == domain.member_devices.size(),
                "node budget or member identity");
        std::map<std::string, size_t> index;
        for (size_t i = 0; i < nodes.size(); ++i)
            require(index.emplace(nodes[i], i).second, "duplicate node");
        std::vector<std::map<size_t, const LinkSpec *>> adjacency(nodes.size());
        std::set<std::string> ids;
        for (const auto &link : topology.links)
            if (link.domain_id == domain.domain_id) {
                require(index.count(link.src_device) && index.count(link.dst_device),
                        "link endpoint outside domain");
                const auto a = index.at(link.src_device), b = index.at(link.dst_device);
                require(a != b && (a >= endpoints.size() || b >= endpoints.size()),
                        "self link or endpoint forwarding");
                require(std::isfinite(link.bandwidth_gbps) && link.bandwidth_gbps >= 1 &&
                            link.bandwidth_gbps <= 1000000 &&
                            std::floor(link.bandwidth_gbps) == link.bandwidth_gbps,
                        "integer Gbps rate required");
                require(std::isfinite(link.latency_us) && link.latency_us >= 0 &&
                            link.latency_us <= 1000 &&
                            std::floor(link.latency_us * 1000) == link.latency_us * 1000,
                        "integer nanosecond delay required");
                require(!link.link_id.empty() && ids.insert(link.link_id).second &&
                            adjacency[a].emplace(b, &link).second &&
                            adjacency[b].emplace(a, &link).second,
                        "duplicate link");
                links.push_back(&link);
                if (a < endpoints.size())
                    access[nodes[a]].push_back(&link);
                if (b < endpoints.size())
                    access[nodes[b]].push_back(&link);
            }
        require(!links.empty() && links.size() <= 128, "link budget");
        for (const auto &endpoint : endpoints)
            require(access[endpoint].size() == 1, "endpoint must have exactly one access link");
        for (size_t source = 0; source < nodes.size(); ++source) {
            std::vector<int> previous(nodes.size(), -1);
            previous[source] = static_cast<int>(source);
            std::deque<size_t> queue{source};
            while (!queue.empty()) {
                const auto at = queue.front();
                queue.pop_front();
                for (const auto &[next, link] : adjacency[at]) {
                    (void)link;
                    if (previous[next] >= 0)
                        continue;
                    previous[next] = static_cast<int>(at);
                    if (next >= endpoints.size())
                        queue.push_back(next);
                }
            }
            for (const auto parent : previous)
                require(parent >= 0, "disconnected graph");
            if (source >= endpoints.size())
                continue;
            for (size_t destination = 0; destination < endpoints.size(); ++destination)
                if (source != destination) {
                    std::vector<LinkSpec> route;
                    auto at = destination;
                    while (at != source) {
                        const auto parent = static_cast<size_t>(previous[at]);
                        route.push_back(*adjacency[at].at(parent));
                        at = parent;
                    }
                    std::reverse(route.begin(), route.end());
                    routes.emplace(std::make_pair(nodes[source], nodes[destination]),
                                   std::move(route));
                }
        }
    }
    void write(const std::string &path, size_t endpoints) const {
        std::ofstream output(path);
        output << endpoints << ' ' << switches.size() << ' ' << links.size() << '\n';
        for (const auto *link : links) {
            const auto a = std::find(nodes.begin(), nodes.end(), link->src_device) - nodes.begin();
            const auto b = std::find(nodes.begin(), nodes.end(), link->dst_device) - nodes.begin();
            output << a << ' ' << b << ' ' << static_cast<uint64_t>(link->bandwidth_gbps) << ' '
                   << static_cast<uint64_t>(link->latency_us * 1000) << '\n';
        }
        require(static_cast<bool>(output), "cannot write native input");
    }
    void verify_native(const std::string &path) const {
        std::map<std::pair<size_t, size_t>, uint64_t> expected, actual;
        for (const auto *link : links) {
            const auto a = std::find(nodes.begin(), nodes.end(), link->src_device) - nodes.begin();
            const auto b = std::find(nodes.begin(), nodes.end(), link->dst_device) - nodes.begin();
            const auto rate = static_cast<uint64_t>(link->bandwidth_gbps * 1e9);
            expected[{a, b}] = rate;
            expected[{b, a}] = rate;
        }
        std::ifstream input(path);
        std::string line;
        std::getline(input, line);
        require(line == "side,node,mac,peer_node,peer_mac,rate_bps,meta_xpu,native_port",
                "native topology header");
        while (std::getline(input, line)) {
            std::vector<std::string> fields;
            std::istringstream row(line);
            std::string field;
            while (std::getline(row, field, ','))
                fields.push_back(field);
            require(fields.size() == 8, "native topology row");
            const auto source = std::stoull(fields[1]), destination = std::stoull(fields[3]),
                       rate = std::stoull(fields[5]);
            require(actual.emplace(std::make_pair(source, destination), rate).second,
                    "duplicate native edge");
        }
        require(actual == expected, "native nodes, peers or rates differ from declared graph");
    }
};
} // namespace TileSim::Fabric
