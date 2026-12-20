#include "S6_Fabric/SueSystemCFabricModule.h"
#include "S6_Fabric/ModularFabric.h"
#include "S6_Fabric/SueFabricModule.h"
#include "S6_Fabric/NativeOnlineFabricModule.h"
#include "Core/TextSupport.h"
#include "S5_Collective/CollectiveStateMachine.h"
#include "S6_Fabric/FlowDesFabricModule.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <limits>
#include <queue>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <variant>

namespace TileSim {
namespace Fabric {

namespace {

using JsonObject = std::map<std::string, struct JsonValue>;
using JsonArray = std::vector<struct JsonValue>;

struct JsonValue {
    using Value = std::variant<std::nullptr_t, bool, double, std::string, JsonArray, JsonObject>;
    Value value;

    bool is_object() const { return std::holds_alternative<JsonObject>(value); }
    bool is_array() const { return std::holds_alternative<JsonArray>(value); }
    bool is_string() const { return std::holds_alternative<std::string>(value); }
    bool is_number() const { return std::holds_alternative<double>(value); }
    bool is_bool() const { return std::holds_alternative<bool>(value); }

    const JsonObject& as_object() const { return std::get<JsonObject>(value); }
    const JsonArray& as_array() const { return std::get<JsonArray>(value); }
    const std::string& as_string() const { return std::get<std::string>(value); }
    double as_number() const { return std::get<double>(value); }
    bool as_bool() const { return std::get<bool>(value); }
};

class JsonParser {
public:
    explicit JsonParser(const std::string& text) : text_(text) {}
    JsonValue parse();

private:
    JsonValue parse_value();
    JsonObject parse_object();
    JsonArray parse_array();
    std::string parse_string();
    double parse_number();
    void skip_ws();
    bool peek(char expected) const;
    void expect(char expected);
    bool match(const char* token);

    const std::string& text_;
    size_t pos_ = 0;
};

template <typename T>
const T* find_if_type(const JsonObject& obj, const std::string& key) {
    auto it = obj.find(key);
    if (it == obj.end()) {
        return nullptr;
    }
    return std::get_if<T>(&it->second.value);
}

std::string get_string(const JsonObject& obj, const std::string& key, const std::string& default_value = "");
double get_number(const JsonObject& obj, const std::string& key, double default_value = 0.0);
std::vector<std::string> get_string_array(const JsonObject& obj, const std::string& key);
std::map<std::string, std::string> get_string_map(const JsonObject& obj, const std::string& key);
SimTime generic_serialization_time(const size_t bytes, const double bandwidth_gbps);
double lookup_param(const ModuleBindingSpec& binding, const std::string& key, double default_value);
bool parse_strict_double(const std::string &text, double &value);
bool parse_strict_uint64(const std::string &text, uint64_t &value);
bool known_profile_selection(const std::string &value);
bool known_profile_source_mode(const std::string &value);
bool known_profile_calibration_level(const std::string &value);
bool known_profile_claim_scope(const std::string &value);
std::string lookup_string(const ModuleBindingSpec& binding, const std::string& key,
                          const std::string& default_value = "");

SimTime generic_serialization_time(const size_t bytes, const double bandwidth_gbps) {
    if (bytes == 0) {
        return 0;
    }
    if (!(bandwidth_gbps > 0.0) || !std::isfinite(bandwidth_gbps)) {
        return std::numeric_limits<SimTime>::max();
    }
    const long double estimate = static_cast<long double>(bytes) * 8000.0L /
                                 static_cast<long double>(bandwidth_gbps);
    if (estimate >= static_cast<long double>(std::numeric_limits<SimTime>::max())) {
        return std::numeric_limits<SimTime>::max();
    }
    return std::max<SimTime>(1, static_cast<SimTime>(std::ceil(estimate)));
}

const DomainSpec *find_owning_domain(const TopologySpec &topology, FabricDomainKind kind,
                                     const std::vector<std::string> &participants);
const DomainSpec* find_domain(const TopologySpec& topology, FabricDomainKind kind);
const ModuleBindingSpec *find_binding(const TopologySpec &topology,
                                      const std::string &binding_name);
std::vector<std::string> default_participants(const TopologySpec &topology, int tp_degree);
std::map<std::string, std::string>
participant_groups_for(const TopologySpec &topology, const std::vector<std::string> &participants);
std::vector<std::vector<std::string>>
participant_partitions_for(const TopologySpec &topology,
                           const std::vector<std::string> &participants);
std::string lower_copy(std::string value);
std::string resolve_collective_algorithm(const RequestSpec &request, const TopologySpec &topology,
                                         FabricDomainKind kind);
std::string compatible_collective_algorithm(const std::string &collective_type,
                                            const std::string &algorithm);
size_t collective_round_count(const std::string &algorithm, const std::string &collective_type,
                              const std::vector<std::string> &participants, size_t message_bytes,
                              const TopologySpec &topology);

} // namespace

bool is_fatal_transfer_failure(const std::string &reason) noexcept {
    return !reason.empty() && reason != "oversubscribed_domain";
}

std::string to_string(FabricDomainKind kind) {
    return kind == FabricDomainKind::ScaleUp ? "scale_up" : "scale_out";
}

std::string to_string(FidelityLevel level) {
    switch (level) {
        case FidelityLevel::Analytical: return "analytical";
        case FidelityLevel::DES: return "des";
        case FidelityLevel::Cycle: return "cycle";
    }
    return "analytical";
}

std::string to_string(const FabricEventKind kind) {
    switch (kind) {
    case FabricEventKind::RouteSelected: return "route_selected";
    case FabricEventKind::Enqueue: return "enqueue";
    case FabricEventKind::CreditWait: return "credit_wait";
    case FabricEventKind::CapacityPressureStart: return "capacity_pressure_start";
    case FabricEventKind::CapacityPressureEnd: return "capacity_pressure_end";
    case FabricEventKind::Dequeue: return "dequeue";
    case FabricEventKind::ServiceStart: return "service_start";
    case FabricEventKind::ServiceComplete: return "service_complete";
    case FabricEventKind::PacketLoss: return "packet_loss";
    case FabricEventKind::Retransmission: return "retransmission";
    case FabricEventKind::CreditReturn: return "credit_return";
    case FabricEventKind::TransferComplete: return "transfer_complete";
    }
    return "unknown";
}

FabricDomainKind fabric_domain_kind_from_string(const std::string& value) {
    return value == "scale_out" ? FabricDomainKind::ScaleOut : FabricDomainKind::ScaleUp;
}

FidelityLevel fidelity_level_from_string(const std::string& value) {
    if (value == "des") {
        return FidelityLevel::DES;
    }
    if (value == "cycle") {
        return FidelityLevel::Cycle;
    }
    return FidelityLevel::Analytical;
}

void write_fabric_execution_trace(std::ostringstream &out, const ExecutionRecord &record) {
    out << "\"retransmission_count\":" << record.retransmission_count << ","
        << "\"flow_control_stall_count\":" << record.flow_control_stall_count << ","
        << "\"actual_path\":[";
    for (size_t index = 0; index < record.actual_path.size(); ++index) {
        if (index > 0) out << ",";
        out << "\"" << TileSim::Core::escape_json_string(record.actual_path[index]) << "\"";
    }
    out << "],\"link_endpoints\":{";
    bool first_link = true;
    for (const auto &[id, endpoints] : record.link_endpoints) {
        if (!first_link) out << ",";
        first_link = false;
        out << "\"" << TileSim::Core::escape_json_string(id) << "\":{\"source\":\""
            << TileSim::Core::escape_json_string(endpoints.first) << "\",\"destination\":\""
            << TileSim::Core::escape_json_string(endpoints.second) << "\"}";
    }
    out << "},\"execution_events\":[";
    for (size_t index = 0; index < record.execution_events.size(); ++index) {
        if (index > 0) out << ",";
        const auto &event = record.execution_events[index];
        out << "{\"kind\":\"" << to_string(event.kind) << "\","
            << "\"phase_id\":\"" << TileSim::Core::escape_json_string(event.phase_id) << "\","
            << "\"link_id\":\"" << TileSim::Core::escape_json_string(event.link_id) << "\","
            << "\"port_id\":\"" << TileSim::Core::escape_json_string(event.port_id) << "\","
            << "\"time_ps\":" << event.time_ps << ","
            << "\"attempt\":" << event.attempt << "}";
    }
    out << "],";
}

std::string SimulationReport::to_json() const {
    std::ostringstream out;
    out << "{";
    out << "\"scenario_name\":\"" << TileSim::Core::escape_json_string(scenario_name) << "\",";
    out << "\"end_to_end_latency_us\":" << std::fixed << std::setprecision(3) << end_to_end_latency_us << ",";
    out << "\"timeline\":[";
    for (size_t i = 0; i < timeline.size(); ++i) {
        const auto& record = timeline[i];
        if (i > 0) {
            out << ",";
        }
        out << "{"
            << "\"request_id\":\"" << TileSim::Core::escape_json_string(record.request_id) << "\","
            << "\"collective_id\":\"" << TileSim::Core::escape_json_string(record.collective_id)
            << "\","
            << "\"phase_id\":\"" << TileSim::Core::escape_json_string(record.phase_id) << "\","
            << "\"collective_algorithm\":\""
            << TileSim::Core::escape_json_string(record.collective_algorithm) << "\","
            << "\"collective_rounds\":" << record.collective_rounds << ","
            << "\"participant_count\":" << record.participant_count << ","
            << "\"module_id\":\"" << TileSim::Core::escape_json_string(record.module_id) << "\","
            << "\"domain_id\":\"" << TileSim::Core::escape_json_string(record.domain_id) << "\","
            << "\"module_kind\":\"" << TileSim::Core::escape_json_string(record.module_kind)
            << "\","
            << "\"fidelity_level\":\"" << TileSim::Core::escape_json_string(record.fidelity_level)
            << "\","
            << "\"release_time_ps\":" << record.release_time_ps << ","
            << "\"memory_latency_ps\":" << record.memory_latency_ps << ","
            << "\"device_latency_ps\":" << record.device_latency_ps << ","
            << "\"start_time_ps\":" << record.start_time_ps << ","
            << "\"finish_time_ps\":" << record.finish_time_ps << ","
            << "\"queue_delay_ps\":" << record.queue_delay_ps << ","
            << "\"serialization_delay_ps\":" << record.serialization_delay_ps << ","
            << "\"congestion_delay_ps\":" << record.congestion_delay_ps << ","
            << "\"profile_queueing_delay_ps\":" << record.profile_queueing_delay_ps << ","
            << "\"propagation_delay_ps\":" << record.propagation_delay_ps << ","
            << "\"service_delay_ps\":" << record.service_delay_ps << ","
            << "\"completion_delay_ps\":" << record.completion_delay_ps << ","
            << "\"backpressure_delay_ps\":" << record.backpressure_delay_ps << ","
            << "\"profile_id\":\"" << TileSim::Core::escape_json_string(record.profile_id)
            << "\",\"profile_selection\":\""
            << TileSim::Core::escape_json_string(record.profile_selection)
            << "\",\"profile_asset_id\":\""
            << TileSim::Core::escape_json_string(record.profile_asset_id)
            << "\",\"profile_asset_sha256\":\""
            << TileSim::Core::escape_json_string(record.profile_asset_sha256)
            << "\",\"profile_source_id\":\""
            << TileSim::Core::escape_json_string(record.profile_source_id)
            << "\",\"profile_generation_path\":\""
            << TileSim::Core::escape_json_string(record.profile_generation_path)
            << "\",\"profile_source_mode\":\""
            << TileSim::Core::escape_json_string(record.profile_source_mode)
            << "\",\"profile_calibration_level\":\""
            << TileSim::Core::escape_json_string(record.profile_calibration_level)
            << "\",\"profile_claim_scope\":\""
            << TileSim::Core::escape_json_string(record.profile_claim_scope) << "\","
            << "\"service_busy_time_ps\":" << record.service_busy_time_ps << ","
            << "\"has_service_busy_time\":" << (record.has_service_busy_time ? "true" : "false")
            << ","
            << "\"elapsed_time_includes_queue_delay\":"
            << (record.elapsed_time_includes_queue_delay ? "true" : "false") << ",";
        write_fabric_execution_trace(out, record);
        out << "\"resource_annotations\":{";
        bool first_annotation = true;
        for (const auto& [key, value] : record.resource_annotations) {
            if (!first_annotation) {
                out << ",";
            }
            first_annotation = false;
            out << "\"" << TileSim::Core::escape_json_string(key) << "\":"
                << "\"" << TileSim::Core::escape_json_string(value) << "\"";
        }
        out << "}}";
    }
    out << "],";
    out << "\"module_stats\":[";
    bool first_module = true;
    for (const auto& [module_id, stats] : module_stats) {
        if (!first_module) {
            out << ",";
        }
        first_module = false;
        out << "{"
            << "\"module_id\":\"" << TileSim::Core::escape_json_string(module_id) << "\","
            << "\"module_kind\":\"" << TileSim::Core::escape_json_string(stats.module_kind) << "\","
            << "\"fidelity_level\":\"" << TileSim::Core::escape_json_string(stats.fidelity_level) << "\","
            << "\"total_bytes\":" << stats.total_bytes << ","
            << "\"total_queue_delay_us\":" << stats.total_queue_delay_us << ","
            << "\"total_congestion_delay_us\":" << stats.total_congestion_delay_us << ","
            << "\"total_runtime_us\":" << stats.total_runtime_us << ","
            << "\"total_algorithm_rounds\":" << stats.total_algorithm_rounds << ","
            << "\"transfers_executed\":" << stats.transfers_executed
            << "}";
    }
    out << "],";
    out << "\"fallback_reasons\":[";
    for (size_t i = 0; i < fallback_reasons.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << "\"" << TileSim::Core::escape_json_string(fallback_reasons[i]) << "\"";
    }
    out << "],";
    out << "\"hotspots\":[";
    for (size_t i = 0; i < hotspots.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        const auto& hotspot = hotspots[i];
        out << "{"
            << "\"hotspot_type\":\"" << TileSim::Core::escape_json_string(hotspot.hotspot_type) << "\","
            << "\"resource_scope\":\"" << TileSim::Core::escape_json_string(hotspot.resource_scope) << "\","
            << "\"phase_id\":\"" << TileSim::Core::escape_json_string(hotspot.phase_id) << "\","
            << "\"time_window_ps\":" << hotspot.time_window_ps << ","
            << "\"required_observation\":\"" << TileSim::Core::escape_json_string(hotspot.required_observation) << "\""
            << "}";
    }
    out << "]";
    out << "}";
    return out.str();
}

FabricRegistry& FabricRegistry::instance() {
    static FabricRegistry registry;
    return registry;
}

void FabricRegistry::register_factory(const std::string& module_name, ModuleFactory factory) {
    factories_[module_name] = std::move(factory);
}

bool FabricRegistry::has_factory(const std::string& module_name) const {
    return factories_.find(module_name) != factories_.end();
}

std::unique_ptr<IFabricModule> FabricRegistry::create(const std::string& module_name) const {
    auto it = factories_.find(module_name);
    if (it == factories_.end()) {
        return nullptr;
    }
    return (it->second)();
}

GenericFabricModule::GenericFabricModule(const std::string& module_id,
                                         FabricDomainKind kind,
                                         FidelityLevel fidelity)
    : module_id_(module_id), kind_(kind), fidelity_(fidelity) {
    stats_.module_id = module_id;
    stats_.module_kind = to_string(kind);
    stats_.fidelity_level = to_string(fidelity);
}

std::string GenericFabricModule::module_id() const { return module_id_; }
FabricDomainKind GenericFabricModule::module_kind() const { return kind_; }
FidelityLevel GenericFabricModule::fidelity_level() const { return fidelity_; }

void GenericFabricModule::load_domain_spec(const DomainSpec& domain_spec,
                                           const ModuleBindingSpec& binding_spec,
                                           const TopologySpec& topology_spec) {
    domain_spec_ = domain_spec;
    binding_spec_ = binding_spec;
    topology_spec_ = topology_spec;
    contention_scope_ = lookup_string(binding_spec_, "contention_scope", "domain");
    disabled_link_ = lookup_string(binding_spec_, "disabled_link_id");
    offline_endpoint_ = lookup_string(binding_spec_, "offline_endpoint");
    reservations_.clear();
    next_available_time_ps_ = 0;

    const bool is_scale_up = kind_ == FabricDomainKind::ScaleUp;
    bandwidth_gbps_ = lookup_param(binding_spec_, "bandwidth_gbps", is_scale_up ? 450.0 : 200.0);
    latency_us_ = lookup_param(binding_spec_, "latency_us", is_scale_up ? 0.8 : 5.0);
    queue_factor_ = lookup_param(binding_spec_, "queue_factor", fidelity_ == FidelityLevel::DES ? 0.25 : 0.05);
    congestion_factor_ = lookup_param(binding_spec_, "congestion_factor", kind_ == FabricDomainKind::ScaleOut ? 0.30 : 0.10);
    oversubscription_factor_ = std::max(1.0, lookup_param(binding_spec_, "oversubscription_factor", 1.0));
    algorithm_latency_weight_ = std::max(0.0, lookup_param(binding_spec_, "algorithm_latency_weight", 0.0));

    profile_id_ = lookup_string(binding_spec_, "profile_id");
    profile_selection_ = lookup_string(binding_spec_, "profile_selection");
    has_calibration_profile_ = !profile_id_.empty();
    profile_timing_invalid_ = false;
    profile_binding_value_invalid_ = false;
    profile_asset_id_ = lookup_string(binding_spec_, "profile_asset_id");
    profile_asset_sha256_ = lookup_string(binding_spec_, "profile_asset_sha256");
    profile_source_id_ = lookup_string(binding_spec_, "profile_source_id");
    profile_generation_path_ = lookup_string(binding_spec_, "profile_generation_path");
    profile_source_mode_ = lookup_string(binding_spec_, "profile_source_mode");
    profile_calibration_level_ = lookup_string(binding_spec_, "profile_calibration_level");
    profile_claim_scope_ = lookup_string(binding_spec_, "profile_claim_scope");
    profile_domain_id_ = lookup_string(binding_spec_, "profile_domain_id");
    profile_domain_kind_ = lookup_string(binding_spec_, "profile_domain_kind");
    profile_gpu_model_ = lookup_string(binding_spec_, "profile_gpu_model");
    profile_node_topology_ = lookup_string(binding_spec_, "profile_node_topology");
    profile_topology_id_ = lookup_string(binding_spec_, "profile_topology_id");
    profile_link_id_ = lookup_string(binding_spec_, "profile_link_id");
    const auto parse_profile_uint64 = [&](const std::string &key, const uint64_t default_value) {
        const auto it = binding_spec_.override_params.find(key);
        if (it == binding_spec_.override_params.end())
            return default_value;
        uint64_t value = 0;
        if (!parse_strict_uint64(it->second, value)) {
            profile_binding_value_invalid_ = true;
            return default_value;
        }
        return value;
    };
    profile_message_min_bytes_ = parse_profile_uint64("profile_message_min_bytes", 0);
    profile_message_max_bytes_ = parse_profile_uint64("profile_message_max_bytes", 0);
    profile_collective_type_ = lower_copy(lookup_string(binding_spec_, "profile_collective_type"));
    profile_algorithm_ = lower_copy(lookup_string(binding_spec_, "profile_algorithm"));
    profile_concurrent_streams_ = lookup_string(binding_spec_, "profile_concurrent_streams") == "true";
    profile_concurrent_flow_count_ =
        std::max<size_t>(1, parse_profile_uint64("profile_concurrent_flow_count", 1));
    profile_collective_rounds_ =
        std::max<size_t>(1, parse_profile_uint64("profile_collective_rounds", 1));
    profile_kv_handoff_ = lookup_string(binding_spec_, "profile_kv_handoff") == "true";
    profile_reference_bytes_ = parse_profile_uint64("profile_reference_bytes", 0);
    const auto parse_profile_ps = [&](const std::string &key) -> SimTime {
        const auto it = binding_spec_.override_params.find(key);
        if (it == binding_spec_.override_params.end())
            return 0;
        double value = 0.0;
        if (!parse_strict_double(it->second, value) || value < 0.0 ||
            value > static_cast<double>(std::numeric_limits<SimTime>::max())) {
            profile_timing_invalid_ = true;
            return 0;
        }
        return static_cast<SimTime>(std::ceil(value));
    };
    profile_serialization_ps_ = parse_profile_ps("profile_serialization_ps");
    profile_queueing_ps_ = parse_profile_ps("profile_queueing_ps");
    profile_propagation_ps_ = parse_profile_ps("profile_propagation_ps");
    profile_service_ps_ = parse_profile_ps("profile_service_ps");
    profile_completion_ps_ = parse_profile_ps("profile_completion_ps");
    profile_backpressure_ps_ = parse_profile_ps("profile_backpressure_ps");
    const auto bandwidth_it =
        binding_spec_.override_params.find("profile_effective_bandwidth_gbps");
    if (bandwidth_it == binding_spec_.override_params.end()) {
        profile_effective_bandwidth_gbps_ = 0.0;
    } else if (!parse_strict_double(bandwidth_it->second, profile_effective_bandwidth_gbps_) ||
               profile_effective_bandwidth_gbps_ < 0.0) {
        profile_timing_invalid_ = true;
        profile_effective_bandwidth_gbps_ = 0.0;
    }
    if (profile_effective_bandwidth_gbps_ > 0.0) {
        bandwidth_gbps_ = profile_effective_bandwidth_gbps_;
    }

    // Keep the physical topology as the source of routing truth.  Older input files may omit
    // link_id, so assign a deterministic local identity only in the module-owned copy; do not
    // synthesize any missing physical links.
    for (size_t index = 0; index < topology_spec_.links.size(); ++index) {
        auto &link = topology_spec_.links[index];
        if (link.link_id.empty()) {
            link.link_id = (link.domain_id.empty() ? domain_spec_.domain_id : link.domain_id) +
                           "::link" + std::to_string(index);
        }
    }
}

bool GenericFabricModule::link_belongs_to_domain(const LinkSpec &link) const {
    if (!link.domain_id.empty() && link.domain_id != domain_spec_.domain_id) {
        return false;
    }
    // A domain's member_devices are the routable endpoints.  Intermediate fabric
    // nodes (switches, routers, bridges) may be absent from that endpoint list,
    // but their physical links still belong to the domain graph.
    return !link.src_device.empty() && !link.dst_device.empty();
}

std::vector<LinkSpec> GenericFabricModule::find_path(const std::string &source,
                                                     const std::string &destination) const {
    if (source.empty() || destination.empty() || source == destination) {
        return {};
    }
    const auto is_member = [&](const std::string &device) {
        return std::find(domain_spec_.member_devices.begin(), domain_spec_.member_devices.end(),
                         device) != domain_spec_.member_devices.end();
    };
    if (!is_member(source) || !is_member(destination)) {
        return {};
    }
    std::queue<std::string> frontier;
    std::set<std::string> visited;
    std::map<std::string, LinkSpec> predecessor;
    frontier.push(source);
    visited.insert(source);
    while (!frontier.empty()) {
        const std::string current = frontier.front();
        frontier.pop();
        for (const auto &physical : topology_spec_.links) {
            if (!link_belongs_to_domain(physical) ||
                (!disabled_link_.empty() && physical.link_id == disabled_link_) ||
                (!offline_endpoint_.empty() &&
                 (physical.src_device == offline_endpoint_ || physical.dst_device == offline_endpoint_))) {
                continue;
            }
            for (const bool reverse : {false, true}) {
                LinkSpec directed = physical;
                if (reverse) {
                    std::swap(directed.src_device, directed.dst_device);
                }
                if (directed.src_device != current || visited.count(directed.dst_device) != 0) {
                    continue;
                }
                predecessor.emplace(directed.dst_device, directed);
                if (directed.dst_device == destination) {
                    std::vector<LinkSpec> path;
                    std::string cursor = destination;
                    while (cursor != source) {
                        const auto found = predecessor.find(cursor);
                        if (found == predecessor.end()) {
                            return {};
                        }
                        path.push_back(found->second);
                        cursor = found->second.src_device;
                    }
                    std::reverse(path.begin(), path.end());
                    return path;
                }
                visited.insert(directed.dst_device);
                frontier.push(directed.dst_device);
            }
        }
    }
    return {};
}

std::vector<std::pair<std::string, std::string>>
GenericFabricModule::endpoint_pairs(const TransferRequest &request) const {
    std::vector<std::pair<std::string, std::string>> pairs;
    if (request.src_endpoints.empty() || request.dst_endpoints.empty()) {
        return pairs;
    }
    const size_t count = std::max(request.src_endpoints.size(), request.dst_endpoints.size());
    pairs.reserve(count);
    const bool shared_participants = request.src_endpoints == request.dst_endpoints && count > 1;
    for (size_t index = 0; index < count; ++index) {
        const size_t destination_index =
            shared_participants ? (index + 1) % request.dst_endpoints.size() :
                                  index % request.dst_endpoints.size();
        pairs.emplace_back(request.src_endpoints[index % request.src_endpoints.size()],
                           request.dst_endpoints[destination_index]);
    }
    return pairs;
}

namespace {
// Lossless outage of a single physical link. The interval is half-open and
// applies to serialization in either direction, never to bits already in flight.
struct LinkOutage {
    std::string id;
    SimTime begin = 0, end = 0, timeout = 0;

    bool read(const ModuleBindingSpec &binding) {
        const auto &params = binding.override_params;
        if (!params.count("outage_link_id") && !params.count("outage_begin_ps") &&
            !params.count("outage_end_ps") && !params.count("outage_timeout_ps"))
            return true;
        id = lookup_string(binding, "outage_link_id");
        return !id.empty() && parse_strict_uint64(lookup_string(binding, "outage_begin_ps"), begin) &&
               parse_strict_uint64(lookup_string(binding, "outage_end_ps"), end) &&
               parse_strict_uint64(lookup_string(binding, "outage_timeout_ps"), timeout) &&
               begin < end && timeout > 0;
    }

    SimTime pause(const LinkSpec &hop, SimTime start, SimTime tx) const {
        if (id.empty() || id != hop.link_id || start >= end || tx == 0 ||
            (start < begin && tx <= begin - start)) return 0;
        return end - std::max(start, begin);
    }
};
} // namespace

bool GenericFabricModule::validate_domain_spec(std::string& reason) const {
    LinkOutage outage;
    if (!outage.read(binding_spec_) || (!outage.id.empty() &&
        (contention_scope_ == "domain" || disabled_link_ == outage.id ||
         std::count_if(topology_spec_.links.begin(), topology_spec_.links.end(),
             [&](const auto &link) { return link_belongs_to_domain(link) && link.link_id == outage.id; }) != 1))) {
        reason = "INVALID_ROUTED_LINK_OUTAGE";
        return false;
    }
    if (contention_scope_ != "domain" &&
        (fidelity_ != FidelityLevel::DES || has_calibration_profile_ ||
         (contention_scope_ != "directed_link" && contention_scope_ != "endpoint_port"))) {
        reason = "ROUTED_CONTENTION_REQUIRES_UNPROFILED_GENERIC_DES";
        return false;
    }
    if ((!disabled_link_.empty() || !offline_endpoint_.empty()) &&
        (contention_scope_ == "domain" ||
         (!disabled_link_.empty() && std::count_if(topology_spec_.links.begin(), topology_spec_.links.end(),
            [&](const auto &link) { return link_belongs_to_domain(link) && link.link_id == disabled_link_; }) != 1) ||
         (!offline_endpoint_.empty() && std::find(domain_spec_.member_devices.begin(),
            domain_spec_.member_devices.end(), offline_endpoint_) == domain_spec_.member_devices.end()))) {
        reason = "INVALID_ROUTED_FAULT_TARGET";
        return false;
    }
    if (fidelity_ == FidelityLevel::Cycle) {
        reason = "generic Cycle approximation was removed; use the explicit S6 Verilator credit-link hotspot backend";
        return false;
    }
    if (domain_spec_.domain_id.empty()) {
        reason = "domain_id is required";
        return false;
    }
    if (domain_spec_.domain_type != kind_) {
        reason = "domain kind does not match module kind";
        return false;
    }
    if (domain_spec_.member_devices.empty()) {
        reason = "domain has no member devices";
        return false;
    }
    if (bandwidth_gbps_ <= 0.0) {
        reason = "bandwidth_gbps must be positive";
        return false;
    }
    if (has_calibration_profile_) {
        if (profile_binding_value_invalid_) {
            reason = "NETWORK_PROFILE_BINDING_VALUE_INVALID";
            return false;
        }
        if (profile_timing_invalid_) {
            reason = "NETWORK_PROFILE_TIMING_INVALID";
            return false;
        }
        if (profile_domain_kind_ != to_string(kind_)) {
            reason = "NETWORK_PROFILE_DOMAIN_MISMATCH";
            return false;
        }
        if (profile_domain_id_.empty() || profile_domain_id_ != domain_spec_.domain_id) {
            reason = "NETWORK_PROFILE_DOMAIN_ID_MISMATCH";
            return false;
        }
        if (profile_selection_.empty() || profile_asset_id_.empty() ||
            profile_asset_sha256_.size() != 64 || profile_source_id_.empty() ||
            profile_generation_path_.empty() || profile_source_mode_.empty() ||
            profile_calibration_level_.empty() || profile_claim_scope_.empty() ||
            profile_gpu_model_.empty() || profile_node_topology_.empty() ||
            profile_topology_id_.empty() || profile_link_id_.empty() || profile_algorithm_.empty()) {
            reason = "NETWORK_PROFILE_LINEAGE_MISSING";
            return false;
        }
        if (!known_profile_selection(profile_selection_) ||
            !known_profile_source_mode(profile_source_mode_) ||
            !known_profile_calibration_level(profile_calibration_level_) ||
            !known_profile_claim_scope(profile_claim_scope_)) {
            reason = "NETWORK_PROFILE_ENUM_INVALID";
            return false;
        }
        if (profile_claim_scope_ == "calibrated_prediction" ||
            profile_claim_scope_ == "held_out_validation") {
            reason = "NETWORK_PROFILE_CLAIM_SCOPE_UNVERIFIED";
            return false;
        }
        if (topology_spec_.topology_name.empty() ||
            topology_spec_.topology_name != profile_node_topology_ ||
            topology_spec_.topology_id.empty() ||
            topology_spec_.topology_id != profile_topology_id_) {
            reason = "NETWORK_PROFILE_TOPOLOGY_IDENTITY_MISMATCH";
            return false;
        }
        for (const auto &member_id : domain_spec_.member_devices) {
            const auto device = std::find_if(
                topology_spec_.devices.begin(), topology_spec_.devices.end(),
                [&](const auto &candidate) { return candidate.device_id == member_id; });
            if (device == topology_spec_.devices.end() || device->device_type != "GPU" ||
                device->gpu_model.empty() || device->gpu_model != profile_gpu_model_) {
                reason = "NETWORK_PROFILE_GPU_IDENTITY_MISMATCH";
                return false;
            }
        }
        const auto link = std::find_if(
            topology_spec_.links.begin(), topology_spec_.links.end(), [&](const auto &candidate) {
                return candidate.link_id == profile_link_id_ &&
                       candidate.domain_id == domain_spec_.domain_id;
            });
        if (link == topology_spec_.links.end()) {
            reason = "NETWORK_PROFILE_LINK_IDENTITY_MISMATCH";
            return false;
        }
        if (profile_kv_handoff_ && profile_collective_type_ != "kv_handoff") {
            reason = "NETWORK_PROFILE_KV_HANDOFF_IDENTITY_MISMATCH";
            return false;
        }
        if (profile_selection_ != "portable_fallback" &&
            (profile_reference_bytes_ == 0 || profile_serialization_ps_ == 0 ||
             profile_effective_bandwidth_gbps_ <= 0.0 || profile_message_min_bytes_ == 0 ||
             profile_message_max_bytes_ < profile_message_min_bytes_ ||
             profile_reference_bytes_ < profile_message_min_bytes_ ||
             profile_reference_bytes_ > profile_message_max_bytes_)) {
            reason = "NETWORK_PROFILE_TIMING_MISSING";
            return false;
        }
    }
    reason.clear();
    return true;
}

FabricCapabilities GenericFabricModule::capabilities() const {
    FabricCapabilities caps;
    caps.supported_topologies = {"mesh", "switch", "hierarchical", "leaf_spine", "fat_tree"};
    caps.supported_transport_modes = {"cut_through", "store_and_forward", "credit_based"};
    caps.supported_failure_modes = {"degraded_link", "fallback_path"};
    return caps;
}

std::string GenericFabricModule::preflight_transfer(const TransferRequest &request) const {
    if (contention_scope_ != "domain" &&
        (request.src_endpoints.size() != 1 || request.dst_endpoints.size() != 1 ||
         request.src_endpoints.front() == request.dst_endpoints.front())) {
        return "ROUTED_CONTENTION_REQUIRES_POINT_TO_POINT_DEMAND";
    }
    // Some calibrated GenericFabricModule unit tests intentionally exercise the
    // aggregate timing contract without endpoint identity.  They do not claim a
    // physical route; endpoint-bearing requests must always be checked against
    // topology.links.
    if (request.src_endpoints.empty() && request.dst_endpoints.empty()) {
        return {};
    }
    if (request.src_endpoints.empty() || request.dst_endpoints.empty()) {
        return "route_unavailable";
    }
    for (const auto &[source, destination] : endpoint_pairs(request)) {
        if (source == destination) {
            continue;
        }
        if (find_path(source, destination).empty()) {
            return "route_unavailable";
        }
    }
    return {};
}

TransferPlan GenericFabricModule::plan_transfer(const TransferRequest& request) {
    TransferPlan plan;
    plan.plan_id = request.phase_id + "::plan";
    plan.domain_id = domain_spec_.domain_id;
    plan.module_binding = binding_spec_.module_name;
    const double collective_rounds = static_cast<double>(std::max<size_t>(1, request.collective_rounds));
    const double round_latency_multiplier = 1.0 + ((collective_rounds - 1.0) * algorithm_latency_weight_);
    long double route_ps = 0.0L;
    for (const auto &[source, destination] : endpoint_pairs(request)) {
        const auto path = find_path(source, destination);
        long double flow_ps = 0.0L;
        if (source != destination && path.empty()) {
            route_ps = std::numeric_limits<SimTime>::max();
            break;
        }
        for (const auto &link : path) {
            const double link_bandwidth = link.bandwidth_gbps > 0.0 ? link.bandwidth_gbps : bandwidth_gbps_;
            const SimTime serialization = generic_serialization_time(request.message_bytes, link_bandwidth);
            const SimTime propagation = link.latency_us > 0.0
                                            ? static_cast<SimTime>(std::ceil(link.latency_us * 1e6))
                                            : static_cast<SimTime>(std::ceil(latency_us_ * 1e6));
            flow_ps += static_cast<long double>(serialization) + propagation;
        }
        route_ps = std::max(route_ps, flow_ps);
    }
    double total_ps = static_cast<double>(route_ps * round_latency_multiplier * oversubscription_factor_);
    if (route_ps == 0.0L && request.src_endpoints.size() <= 1) {
        const double serialization_seconds = static_cast<double>(request.message_bytes) * 8.0 /
                                              (bandwidth_gbps_ * 1e9);
        total_ps = (latency_us_ * round_latency_multiplier) * 1e6 +
                   (serialization_seconds * 1e12 * oversubscription_factor_);
    }
    if (has_calibration_profile_ && profile_selection_ != "portable_fallback") {
        const double scale = profile_reference_bytes_ == 0
                                 ? 1.0
                                 : static_cast<double>(request.message_bytes) /
                                       static_cast<double>(profile_reference_bytes_);
        total_ps = static_cast<double>(profile_queueing_ps_) +
                   static_cast<double>(profile_serialization_ps_) * scale +
                   static_cast<double>(profile_propagation_ps_) +
                   static_cast<double>(profile_service_ps_) +
                   static_cast<double>(profile_completion_ps_) +
                   static_cast<double>(profile_backpressure_ps_);
    }
    if (total_ps >= static_cast<double>(std::numeric_limits<SimTime>::max())) {
        plan.estimated_duration_ps = std::numeric_limits<SimTime>::max();
    } else {
        plan.estimated_duration_ps = static_cast<SimTime>(std::ceil(total_ps));
    }
    return plan;
}

// Store-and-forward reservations are published only after the entire path
// fits. A later submission may use an idle gap before a downstream reservation.
bool GenericFabricModule::reserve_path(const TransferRequest &request,
                                       const ExecutionContext &context, TransferResult &result) {
    const auto path = find_path(request.src_endpoints.front(), request.dst_endpoints.front());
    struct Slot {
        Resource key;
        SimTime begin;
        SimTime end;
    };
    std::vector<Slot> pending;
    LinkOutage outage;
    if (!outage.read(binding_spec_)) {
        result.fallback_reason = "INVALID_ROUTED_LINK_OUTAGE";
        return false;
    }
    const auto limit = std::numeric_limits<SimTime>::max();
    const auto emit = [&](FabricEventKind kind, const std::string &link, SimTime when) {
        result.execution_events.push_back({kind, request.phase_id, link, {}, when, 0});
    };
    result.start_time_ps = context.logical_time_ps;
    result.elapsed_time_includes_queue_delay = true;
    result.service_busy_time_ps = result.serialization_delay_ps;
    SimTime cursor = std::max(context.logical_time_ps, next_available_time_ps_);
    emit(FabricEventKind::RouteSelected, {}, context.logical_time_ps);
    for (size_t i = 0; i < path.size(); ++i) {
        const auto &hop = path[i];
        const auto tx = generic_serialization_time(request.message_bytes,
            hop.bandwidth_gbps > 0 ? hop.bandwidth_gbps : bandwidth_gbps_);
        const auto latency = static_cast<SimTime>(std::ceil(
            (hop.latency_us > 0 ? hop.latency_us : latency_us_) * 1e6));
        std::vector<Resource> keys{{hop.src_device, hop.dst_device}};
        if (contention_scope_ == "endpoint_port") {
            if (i == 0) keys.emplace_back("", hop.src_device);
            if (i + 1 == path.size()) keys.emplace_back(hop.dst_device, "");
        }
        emit(FabricEventKind::Enqueue, hop.link_id, cursor);
        SimTime start = cursor;
        for (;;) {
            const auto before = start;
            for (const auto &key : keys) {
                const auto owner = reservations_.find(key);
                if (owner == reservations_.end() || tx == 0) continue;
                const auto &calendar = owner->second;
                auto next = calendar.upper_bound(start);
                if (next != calendar.begin()) start = std::max(start, std::prev(next)->second);
                if (next != calendar.end()) {
                    const auto gap = next->first - start;
                    if (gap < tx || gap - tx < outage.pause(hop, start, tx)) start = next->second;
                }
            }
            if (before == start) break;
        }
        const auto pause = outage.pause(hop, start, tx);
        if (pause > outage.timeout) {
            result.fallback_reason = "link_outage_timeout";
            result.finish_time_ps = std::max(start, outage.begin) + outage.timeout;
            return false;
        }
        if (start > limit - tx || start + tx > limit - pause ||
            start + tx + pause > limit - latency) return false;
        const auto finish = start + tx + pause;
        if (start > cursor) {
            ++result.flow_control_stall_count;
            result.queue_delay_ps += start - cursor;
            emit(FabricEventKind::CreditWait, hop.link_id, cursor);
        }
        emit(FabricEventKind::Dequeue, hop.link_id, start);
        if (pause) {
            if (start < outage.begin) {
                emit(FabricEventKind::ServiceStart, hop.link_id, start);
                emit(FabricEventKind::ServiceComplete, hop.link_id, outage.begin);
            }
            emit(FabricEventKind::CapacityPressureStart, hop.link_id, std::max(start, outage.begin));
            emit(FabricEventKind::CapacityPressureEnd, hop.link_id, outage.end);
            result.queue_delay_ps += pause;
            ++result.flow_control_stall_count;
            result.resource_usage["link_outage_ps"] = static_cast<double>(pause);
        }
        emit(FabricEventKind::ServiceStart, hop.link_id, pause ? outage.end : start);
        emit(FabricEventKind::ServiceComplete, hop.link_id, finish);
        for (const auto &key : keys)
            if (tx != 0) pending.push_back({key, start, finish});
        cursor = finish + latency;
        emit(FabricEventKind::CreditReturn, hop.link_id, cursor);
    }
    if (cursor > limit - result.congestion_delay_ps) return false;
    result.finish_time_ps = cursor + result.congestion_delay_ps;
    emit(FabricEventKind::TransferComplete, {}, result.finish_time_ps);
    for (const auto &slot : pending) {
        auto &calendar = reservations_[slot.key];
        auto begin = slot.begin, end = slot.end;
        const auto next = calendar.lower_bound(begin);
        if (next != calendar.begin() && std::prev(next)->second == begin) {
            begin = std::prev(next)->first;
            calendar.erase(std::prev(next));
        }
        if (next != calendar.end() && next->first == end) {
            end = next->second;
            calendar.erase(next);
        }
        calendar.emplace(begin, end);
    }
    result.resource_usage["directed_link_reservations"] = static_cast<double>(path.size());
    result.resource_usage["endpoint_port_reservations"] = contention_scope_ == "endpoint_port" ? 2.0 : 0.0;
    return true;
}

TransferResult GenericFabricModule::execute_transfer(const TransferRequest& request,
                                                     const ExecutionContext& context) {
    TransferResult result;
    const auto route_failure = preflight_transfer(request);
    if (!route_failure.empty()) {
        result.start_time_ps = context.logical_time_ps;
        result.finish_time_ps = context.logical_time_ps;
        result.fallback_reason = route_failure;
        return result;
    }
    if (has_calibration_profile_) {
        if (profile_selection_ != "portable_fallback" &&
            (request.message_bytes < profile_message_min_bytes_ ||
             request.message_bytes > profile_message_max_bytes_)) {
            result.start_time_ps = context.logical_time_ps;
            result.finish_time_ps = context.logical_time_ps;
            result.fallback_reason = "NETWORK_PROFILE_MESSAGE_RANGE_MISMATCH";
            return result;
        }
        if (!profile_collective_type_.empty() &&
            profile_collective_type_ != lower_copy(request.collective_type) &&
            !(profile_kv_handoff_ && lower_copy(request.collective_type) == "kv_handoff")) {
            result.start_time_ps = context.logical_time_ps;
            result.finish_time_ps = context.logical_time_ps;
            result.fallback_reason = "NETWORK_PROFILE_COLLECTIVE_MISMATCH";
            return result;
        }
        if (profile_kv_handoff_ != (lower_copy(request.collective_type) == "kv_handoff")) {
            result.start_time_ps = context.logical_time_ps;
            result.finish_time_ps = context.logical_time_ps;
            result.fallback_reason = "NETWORK_PROFILE_KV_HANDOFF_IDENTITY_MISMATCH";
            return result;
        }
        if (profile_algorithm_.empty() ||
            profile_algorithm_ != lower_copy(request.algorithm_hint) ||
            profile_concurrent_streams_ != request.concurrent_streams ||
            profile_concurrent_flow_count_ != request.concurrent_flow_count ||
            profile_collective_rounds_ != std::max<size_t>(1, request.collective_rounds)) {
            result.start_time_ps = context.logical_time_ps;
            result.finish_time_ps = context.logical_time_ps;
            result.fallback_reason = "NETWORK_PROFILE_CONDITION_MISMATCH";
            return result;
        }
    }
    const TransferPlan plan = plan_transfer(request);

    result.start_time_ps = std::max(context.logical_time_ps, next_available_time_ps_);
    result.queue_delay_ps = result.start_time_ps - context.logical_time_ps;
    result.profile_id = profile_id_;
    result.profile_selection = profile_selection_;
    result.profile_asset_id = profile_asset_id_;
    result.profile_asset_sha256 = profile_asset_sha256_;
    result.profile_source_id = profile_source_id_;
    result.profile_generation_path = profile_generation_path_;
    result.profile_source_mode = profile_source_mode_;
    result.profile_calibration_level = profile_calibration_level_;
    result.profile_claim_scope = profile_claim_scope_;
    if (has_calibration_profile_ && profile_selection_ != "portable_fallback") {
        const double scale = profile_reference_bytes_ == 0
                                 ? 1.0
                                 : static_cast<double>(request.message_bytes) /
                                       static_cast<double>(profile_reference_bytes_);
        result.profile_queueing_delay_ps = profile_queueing_ps_;
        result.serialization_delay_ps = static_cast<SimTime>(
            std::ceil(static_cast<double>(profile_serialization_ps_) * scale));
        result.propagation_delay_ps = profile_propagation_ps_;
        result.service_delay_ps = static_cast<SimTime>(std::ceil(
            static_cast<double>(profile_service_ps_)));
        result.completion_delay_ps = profile_completion_ps_;
        result.backpressure_delay_ps = profile_backpressure_ps_;
        result.congestion_delay_ps = result.profile_queueing_delay_ps + result.backpressure_delay_ps;
    } else {
        result.serialization_delay_ps = plan.estimated_duration_ps;
        if (fidelity_ == FidelityLevel::DES) {
            result.congestion_delay_ps = static_cast<SimTime>(static_cast<double>(plan.estimated_duration_ps) * (queue_factor_ + congestion_factor_));
        } else {
            result.congestion_delay_ps = static_cast<SimTime>(static_cast<double>(plan.estimated_duration_ps) * congestion_factor_ * 0.25);
        }
        result.service_delay_ps = 0;
    }

    const auto checked_sum = [](const std::initializer_list<SimTime> values, SimTime &out) {
        out = 0;
        for (const auto value : values) {
            if (out > std::numeric_limits<SimTime>::max() - value) return false;
            out += value;
        }
        return true;
    };
    const bool active_calibrated_profile =
        has_calibration_profile_ && profile_selection_ != "portable_fallback";
    if (!active_calibrated_profile && !endpoint_pairs(request).empty()) {
        const SimTime topology_congestion_delay = result.congestion_delay_ps;
        SimTime representative_serialization = 0;
        SimTime representative_propagation = 0;
        SimTime representative_total = 0;
        for (const auto &[source, destination] : endpoint_pairs(request)) {
            SimTime path_serialization = 0;
            SimTime path_propagation = 0;
            for (const auto &link : find_path(source, destination)) {
                const SimTime serialization = generic_serialization_time(
                    request.message_bytes,
                    link.bandwidth_gbps > 0.0 ? link.bandwidth_gbps : bandwidth_gbps_);
                const SimTime propagation = link.latency_us > 0.0
                                                 ? static_cast<SimTime>(std::ceil(link.latency_us * 1e6))
                                                 : static_cast<SimTime>(std::ceil(latency_us_ * 1e6));
                if (path_serialization > std::numeric_limits<SimTime>::max() - serialization ||
                    path_propagation > std::numeric_limits<SimTime>::max() - propagation) {
                    result.fallback_reason = "NETWORK_PROFILE_TIMELINE_OVERFLOW";
                    result.start_time_ps = context.logical_time_ps;
                    result.finish_time_ps = context.logical_time_ps;
                    return result;
                }
                path_serialization += serialization;
                path_propagation += propagation;
            }
            const SimTime path_total =
                path_serialization > std::numeric_limits<SimTime>::max() - path_propagation
                    ? std::numeric_limits<SimTime>::max()
                    : path_serialization + path_propagation;
            if (path_total > representative_total) {
                representative_total = path_total;
                representative_serialization = path_serialization;
                representative_propagation = path_propagation;
            }
        }
        result.serialization_delay_ps = representative_serialization;
        result.propagation_delay_ps = representative_propagation;
        // Keep the fidelity-specific queue/congestion model in addition to the
        // physical serialization and propagation terms.  The latter now come
        // from the selected links, while this modeled wait remains observable in
        // the same metrics as the legacy aggregate path.
        result.congestion_delay_ps = topology_congestion_delay;
    }
    const SimTime generic_congestion_delay = active_calibrated_profile ? 0 : result.congestion_delay_ps;
    SimTime elapsed = 0;
    if (!checked_sum({result.serialization_delay_ps, result.profile_queueing_delay_ps,
                      result.propagation_delay_ps, result.service_delay_ps,
                      result.completion_delay_ps, result.backpressure_delay_ps,
                      generic_congestion_delay}, elapsed) ||
        result.start_time_ps > std::numeric_limits<SimTime>::max() - elapsed) {
        result.finish_time_ps = result.start_time_ps;
        result.fallback_reason = "NETWORK_PROFILE_TIMELINE_OVERFLOW";
        return result;
    }
    result.finish_time_ps = result.start_time_ps + elapsed;
    result.service_busy_time_ps = result.finish_time_ps - result.start_time_ps;
    result.has_service_busy_time = true;
    result.resource_usage["bandwidth_gbps"] = bandwidth_gbps_;
    result.resource_usage["oversubscription_factor"] = oversubscription_factor_;
    result.resource_usage["participant_count"] = static_cast<double>(request.participant_count);
    result.resource_usage["collective_rounds"] = static_cast<double>(std::max<size_t>(1, request.collective_rounds));
    result.resource_usage["algorithm_latency_weight"] = algorithm_latency_weight_;
    if (has_calibration_profile_) {
        result.resource_usage["profile_effective_bandwidth_gbps"] = profile_effective_bandwidth_gbps_;
        result.resource_usage["profile_queueing_ps"] = static_cast<double>(result.profile_queueing_delay_ps);
        result.resource_usage["profile_propagation_ps"] = static_cast<double>(result.propagation_delay_ps);
        result.resource_usage["profile_service_ps"] = static_cast<double>(result.service_delay_ps);
        result.resource_usage["profile_completion_ps"] = static_cast<double>(result.completion_delay_ps);
        result.resource_usage["profile_backpressure_ps"] = static_cast<double>(result.backpressure_delay_ps);
    }

    // Preserve the actual physical route independently of the aggregate timing
    // estimate.  The first non-local endpoint pair is the representative path
    // for this aggregate transfer; all paths are retained in link_endpoints.
    for (const auto &[source, destination] : endpoint_pairs(request)) {
        if (source == destination) {
            continue;
        }
        const auto path = find_path(source, destination);
        if (path.empty()) {
            continue; // preflight already made this impossible; keep this defensive.
        }
        if (result.actual_path.empty()) {
            result.actual_path.push_back(source);
            for (const auto &link : path) {
                result.actual_path.push_back(link.dst_device);
            }
        }
        for (const auto &link : path) {
            result.link_endpoints.emplace(link.link_id,
                                          std::make_pair(link.src_device, link.dst_device));
        }
    }
    if (contention_scope_ != "domain") {
        if (!reserve_path(request, context, result)) {
            TransferResult failure;
            failure.start_time_ps = failure.finish_time_ps = context.logical_time_ps;
            if (!result.fallback_reason.empty()) {
                failure.fallback_reason = result.fallback_reason;
                failure.finish_time_ps = std::max(context.logical_time_ps, result.finish_time_ps);
            } else {
                failure.fallback_reason = "NETWORK_PROFILE_TIMELINE_OVERFLOW";
            }
            return failure;
        }
    } else if (!result.actual_path.empty()) {
        result.execution_events.push_back(
            {FabricEventKind::RouteSelected, request.phase_id, {}, {}, result.start_time_ps, 0});
        SimTime cursor = result.start_time_ps;
        const auto first_pair = endpoint_pairs(request).empty()
                                    ? std::pair<std::string, std::string>{}
                                    : endpoint_pairs(request).front();
        const auto representative_path = first_pair.first == first_pair.second
                                             ? std::vector<LinkSpec>{}
                                             : find_path(first_pair.first, first_pair.second);
        for (const auto &link : representative_path) {
            result.execution_events.push_back(
                {FabricEventKind::Enqueue, request.phase_id, link.link_id, {}, cursor, 0});
            result.execution_events.push_back(
                {FabricEventKind::Dequeue, request.phase_id, link.link_id, {}, cursor, 0});
            result.execution_events.push_back(
                {FabricEventKind::ServiceStart, request.phase_id, link.link_id, {}, cursor, 0});
            const SimTime hop_serialization = generic_serialization_time(
                request.message_bytes, link.bandwidth_gbps > 0.0 ? link.bandwidth_gbps : bandwidth_gbps_);
            const SimTime hop_latency = link.latency_us > 0.0
                                            ? static_cast<SimTime>(std::ceil(link.latency_us * 1e6))
                                            : static_cast<SimTime>(std::ceil(latency_us_ * 1e6));
            const SimTime hop_elapsed =
                hop_serialization > std::numeric_limits<SimTime>::max() - hop_latency
                    ? std::numeric_limits<SimTime>::max()
                    : hop_serialization + hop_latency;
            cursor = cursor > std::numeric_limits<SimTime>::max() - hop_elapsed
                         ? result.finish_time_ps
                         : std::min(result.finish_time_ps, cursor + hop_elapsed);
            result.execution_events.push_back(
                {FabricEventKind::ServiceComplete, request.phase_id, link.link_id, {}, cursor, 0});
            result.execution_events.push_back(
                {FabricEventKind::CreditReturn, request.phase_id, link.link_id, {}, cursor, 0});
        }
        result.execution_events.push_back(
            {FabricEventKind::TransferComplete, request.phase_id, {}, {}, result.finish_time_ps, 0});
    }

    if (oversubscription_factor_ > 1.0) {
        result.fallback_reason = "oversubscribed_domain";
    }

    if (contention_scope_ == "domain") next_available_time_ps_ = result.finish_time_ps;
    stats_.total_bytes += static_cast<std::uint64_t>(request.message_bytes);
    stats_.total_queue_delay_us += static_cast<double>(result.queue_delay_ps) / 1e6;
    stats_.total_congestion_delay_us += static_cast<double>(result.congestion_delay_ps) / 1e6;
    stats_.total_runtime_us += static_cast<double>(result.finish_time_ps - context.logical_time_ps) / 1e6;
    stats_.transfers_executed += 1;
    stats_.total_algorithm_rounds += static_cast<double>(std::max<size_t>(1, request.collective_rounds));

    const double queue_delay_us = static_cast<double>(result.queue_delay_ps) / 1e6;
    if (queue_delay_us > 10.0 || result.congestion_delay_ps > result.serialization_delay_ps / 2) {
        stats_.hotspots.push_back(request.phase_id);
    }

    return result;
}

void GenericFabricModule::reserve_resources(const Reservation& reservation) {
    next_available_time_ps_ = std::max(next_available_time_ps_, reservation.finish_time_ps);
}

void GenericFabricModule::release_resources(const Reservation& reservation) {
    if (reservation.finish_time_ps >= next_available_time_ps_) {
        next_available_time_ps_ = reservation.finish_time_ps;
    }
}

ModuleStats GenericFabricModule::collect_stats() const {
    return stats_;
}

std::string GenericFabricModule::export_debug_state() const {
    std::ostringstream out;
    out << "module=" << module_id_
        << ",domain=" << domain_spec_.domain_id
        << ",next_available_time_ps=" << next_available_time_ps_
        << ",bandwidth_gbps=" << bandwidth_gbps_
        << ",latency_us=" << latency_us_;
    return out.str();
}

CollectivePlan HierarchicalCollectivePlanner::plan_request(const RequestSpec &request,
                                                           const TopologySpec &topology) const {
    CollectivePlan plan;
    plan.collective_id = request.request_id + "::" + request.collective_type;

    std::vector<std::string> participants = request.participants.empty()
                                                ? default_participants(topology, request.tp_degree)
                                                : request.participants;

    const DomainSpec *scale_up = find_domain(topology, FabricDomainKind::ScaleUp);
    const DomainSpec *scale_out = find_domain(topology, FabricDomainKind::ScaleOut);
    const std::string collective_type = lower_copy(request.collective_type);
    const bool split_allreduce =
        scale_up != nullptr && scale_out != nullptr && collective_type == "allreduce";
    const auto participant_partitions = participant_partitions_for(topology, participants);
    const bool partitioned_allreduce = split_allreduce && participant_partitions.size() > 1;
    std::vector<std::string> group_leaders;
    if (partitioned_allreduce) {
        group_leaders.reserve(participant_partitions.size());
        for (const auto &partition : participant_partitions) {
            group_leaders.push_back(partition.front());
        }
    }
    std::vector<std::string> local_reduce_phase_ids;

    if (scale_up != nullptr && (scale_out == nullptr || split_allreduce)) {
        const auto add_scale_up_reduce = [&](const std::vector<std::string> &phase_participants,
                                             const size_t partition_index) {
            const DomainSpec *owning_scale_up =
                find_owning_domain(topology, FabricDomainKind::ScaleUp, phase_participants);
            CollectivePhase phase;
            phase.phase_id = plan.collective_id + "::su_reduce";
            if (partitioned_allreduce) {
                phase.phase_id += "::group" + std::to_string(partition_index);
            }
            if (owning_scale_up != nullptr) {
                phase.domain_id = owning_scale_up->domain_id;
                phase.module_binding = owning_scale_up->module_binding;
                phase.required_fidelity = owning_scale_up->default_fidelity;
            }
            phase.collective_type = split_allreduce ? "Reduce" : request.collective_type;
            phase.collective_algorithm =
                split_allreduce
                    ? "tree"
                    : compatible_collective_algorithm(
                          phase.collective_type, resolve_collective_algorithm(
                                                     request, topology, FabricDomainKind::ScaleUp));
            phase.message_bytes = request.message_size_bytes;
            phase.collective_rounds =
                collective_round_count(phase.collective_algorithm, phase.collective_type,
                                       phase_participants, phase.message_bytes, topology);
            if (phase.module_binding == systemc_name) {
                if (split_allreduce) throw std::runtime_error("SUE_CROSS_DOMAIN_UNSUPPORTED");
                std::transform(phase.collective_type.begin(), phase.collective_type.end(),
                               phase.collective_type.begin(), [](unsigned char c) { return std::tolower(c); });
                phase.collective_algorithm = "whole_group";
                phase.collective_rounds = 1;
            }
            phase.transport_hint = "domain_local";
            phase.cross_domain_role = split_allreduce ? "reduce_local" : "single_domain";
            phase.participants = phase_participants;
            phase.participant_groups = participant_groups_for(topology, phase.participants);
            if (split_allreduce) {
                local_reduce_phase_ids.push_back(phase.phase_id);
            }
            plan.phases.push_back(std::move(phase));
        };
        if (partitioned_allreduce) {
            for (size_t index = 0; index < participant_partitions.size(); ++index) {
                if (participant_partitions[index].size() > 1) {
                    add_scale_up_reduce(participant_partitions[index], index);
                }
            }
        } else {
            add_scale_up_reduce(participants, 0);
        }
    }

    if (scale_out != nullptr) {
        const auto &phase_participants = partitioned_allreduce ? group_leaders : participants;
        const DomainSpec *owning_scale_out =
            find_owning_domain(topology, FabricDomainKind::ScaleOut, phase_participants);
        CollectivePhase phase;
        phase.phase_id = plan.collective_id + "::so_exchange";
        if (owning_scale_out != nullptr) {
            phase.domain_id = owning_scale_out->domain_id;
            phase.module_binding = owning_scale_out->module_binding;
            phase.required_fidelity = owning_scale_out->default_fidelity;
        }
        phase.collective_type = request.collective_type;
        phase.collective_algorithm = compatible_collective_algorithm(
            phase.collective_type,
            resolve_collective_algorithm(request, topology, FabricDomainKind::ScaleOut));
        phase.collective_rounds =
            collective_round_count(phase.collective_algorithm, phase.collective_type,
                                   phase_participants, request.message_size_bytes, topology);
        phase.transport_hint = "cross_node";
        phase.cross_domain_role = split_allreduce ? "exchange_global" : "single_domain";
        phase.message_bytes = request.message_size_bytes;
        phase.participants = phase_participants;
        phase.participant_groups = participant_groups_for(topology, phase.participants);
        phase.dependency_phase_ids = local_reduce_phase_ids;
        if (!phase.dependency_phase_ids.empty()) {
            phase.dependency_phase_id = phase.dependency_phase_ids.back();
        }
        plan.phases.push_back(std::move(phase));
    }

    if (split_allreduce) {
        const std::string exchange_phase_id = plan.phases.back().phase_id;
        const auto add_scale_up_broadcast = [&](const std::vector<std::string> &phase_participants,
                                                const size_t partition_index) {
            const DomainSpec *owning_scale_up =
                find_owning_domain(topology, FabricDomainKind::ScaleUp, phase_participants);
            CollectivePhase phase;
            phase.phase_id = plan.collective_id + "::su_distribute";
            if (partitioned_allreduce) {
                phase.phase_id += "::group" + std::to_string(partition_index);
            }
            if (owning_scale_up != nullptr) {
                phase.domain_id = owning_scale_up->domain_id;
                phase.module_binding = owning_scale_up->module_binding;
                phase.required_fidelity = owning_scale_up->default_fidelity;
            }
            phase.collective_type = "Broadcast";
            phase.collective_algorithm = "tree";
            phase.message_bytes = request.message_size_bytes;
            phase.collective_rounds =
                collective_round_count(phase.collective_algorithm, phase.collective_type,
                                       phase_participants, phase.message_bytes, topology);
            phase.transport_hint = "domain_local";
            phase.cross_domain_role = "broadcast_local";
            phase.participants = phase_participants;
            phase.participant_groups = participant_groups_for(topology, phase.participants);
            phase.dependency_phase_id = exchange_phase_id;
            phase.dependency_phase_ids = {exchange_phase_id};
            plan.phases.push_back(std::move(phase));
        };
        if (partitioned_allreduce) {
            for (size_t index = 0; index < participant_partitions.size(); ++index) {
                if (participant_partitions[index].size() > 1) {
                    add_scale_up_broadcast(participant_partitions[index], index);
                }
            }
        } else {
            add_scale_up_broadcast(participants, 0);
        }
    }

    if (plan.phases.empty()) {
        CollectivePhase phase;
        phase.phase_id = plan.collective_id + "::fallback";
        phase.collective_type = request.collective_type;
        phase.collective_algorithm = "direct";
        phase.collective_rounds = 1;
        phase.message_bytes = request.message_size_bytes;
        phase.participants = participants;
        phase.participant_groups = participant_groups_for(topology, phase.participants);
        plan.phases.push_back(std::move(phase));
    }

    return plan;
}

std::string FidelityController::select_module(const DomainSpec&,
                                              const std::string& configured_module) const {
    return configured_module;
}

HotspotTicket FidelityController::escalate_module(const CollectivePhase& phase,
                                                  const TransferResult& result) const {
    HotspotTicket hotspot;
    if (result.queue_delay_ps == 0 && result.congestion_delay_ps == 0) {
        return hotspot;
    }
    hotspot.hotspot_type = result.queue_delay_ps > result.congestion_delay_ps ? "queue_delay" : "congestion_delay";
    hotspot.resource_scope = phase.domain_id;
    hotspot.phase_id = phase.phase_id;
    hotspot.time_window_ps = result.finish_time_ps - result.start_time_ps;
    hotspot.required_observation = "module_upgrade_candidate";
    return hotspot;
}

std::string FidelityController::fallback_module(const CollectivePhase& phase,
                                                const std::string& reason) const {
    return phase.module_binding + "::fallback::" + reason;
}

SimulationReport AstraStyleEventExecutor::run(const ScenarioSpec& scenario) {
    register_builtin_fabric_modules();

    SimulationReport report;
    report.scenario_name = scenario.scenario_name;
    std::map<std::string, std::unique_ptr<IFabricModule>> module_instances;

    for (const auto& domain : scenario.topology.domains) {
        const ModuleBindingSpec* binding = find_binding(scenario.topology, domain.module_binding);
        if (binding == nullptr) {
            report.fallback_reasons.push_back(domain.domain_id + ":missing_module_binding");
            continue;
        }
        auto module = FabricRegistry::instance().create(binding->module_name);
        if (module == nullptr) {
            report.fallback_reasons.push_back(binding->module_name + ":factory_not_registered");
            continue;
        }
        module->load_domain_spec(domain, *binding, scenario.topology);
        std::string reason;
        if (!module->validate_domain_spec(reason)) {
            report.fallback_reasons.push_back(domain.domain_id + ":" + reason);
            continue;
        }
        module_instances[domain.domain_id] = std::move(module);
    }

    HierarchicalCollectivePlanner planner;
    FidelityController fidelity_controller;
    SimTime logical_time_ps = 0;
    std::vector<const RequestSpec*> scheduled_requests;
    scheduled_requests.reserve(scenario.requests.size());
    for (const auto& request : scenario.requests) {
        scheduled_requests.push_back(&request);
    }
    std::stable_sort(scheduled_requests.begin(), scheduled_requests.end(),
                     [](const RequestSpec* lhs, const RequestSpec* rhs) {
                         return lhs->release_time_ps + lhs->memory_latency_ps + lhs->device_latency_ps <
                                rhs->release_time_ps + rhs->memory_latency_ps + rhs->device_latency_ps;
                     });

    std::map<std::string, size_t> occurrences;
    for (const auto* request_ptr : scheduled_requests) {
        const RequestSpec& request = *request_ptr;
        const SimTime resource_ready_time_ps =
            request.release_time_ps + request.memory_latency_ps + request.device_latency_ps;
        const SimTime request_start_time_ps = std::max(logical_time_ps, resource_ready_time_ps);
        CollectivePlan plan = planner.plan_request(request, scenario.topology);
        // One logical request can have multiple prefill/decode invocations.
        if (plan.phases.size() == 1 && plan.phases.front().module_binding == systemc_name) {
            auto &stage = plan.phases.front();
            const auto suffix = "::occurrence_" + std::to_string(occurrences[plan.collective_id]++);
            plan.collective_id += suffix;
            stage.phase_id += suffix;
        }
        std::map<std::string, SimTime> phase_finish_times;
        for (const auto& phase : plan.phases) {
            SimTime phase_ready_time_ps = request_start_time_ps;
            std::vector<std::string> dependencies = phase.dependency_phase_ids;
            if (dependencies.empty() && !phase.dependency_phase_id.empty()) {
                dependencies.push_back(phase.dependency_phase_id);
            }
            bool dependencies_satisfied = true;
            for (const auto &dependency : dependencies) {
                const auto completed = phase_finish_times.find(dependency);
                if (completed == phase_finish_times.end()) {
                    report.fallback_reasons.push_back(phase.phase_id +
                                                      ":dependency_not_completed:" + dependency);
                    dependencies_satisfied = false;
                    break;
                }
                phase_ready_time_ps = std::max(phase_ready_time_ps, completed->second);
            }
            if (!dependencies_satisfied) {
                break;
            }
            if (phase.domain_id.empty()) {
                report.fallback_reasons.push_back(phase.phase_id + ":no_domain_available");
                continue;
            }

            auto it = module_instances.find(phase.domain_id);
            if (it == module_instances.end()) {
                report.fallback_reasons.push_back(phase.phase_id + ":domain_module_not_loaded");
                continue;
            }

            TransferRequest transfer;
            transfer.request_id = request.request_id;
            transfer.collective_id = plan.collective_id;
            transfer.phase_id = phase.phase_id;
            transfer.collective_type = phase.collective_type;
            transfer.collective_role = phase.cross_domain_role;
            transfer.src_endpoints = phase.participants;
            transfer.dst_endpoints = phase.participants;
            transfer.message_bytes = phase.message_bytes;
            transfer.transport_hint = phase.transport_hint;
            transfer.algorithm_hint = phase.collective_algorithm;
            transfer.participant_count = phase.participants.size();
            transfer.collective_rounds = phase.collective_rounds;
            transfer.path_hint = phase.domain_id;
            transfer.dependency_tag = phase.dependency_phase_id;
            transfer.qos_class = request.phase;
            transfer.participant_groups = phase.participant_groups;

            ExecutionContext context;
            context.logical_time_ps = phase_ready_time_ps;
            context.request_id = request.request_id;

            TransferResult result = it->second->execute_transfer(transfer, context);

            ExecutionRecord record;
            record.request_id = request.request_id;
            record.collective_id = plan.collective_id;
            record.phase_id = phase.phase_id;
            record.collective_algorithm = phase.collective_algorithm;
            record.collective_rounds = phase.collective_rounds;
            record.participant_count = phase.participants.size();
            record.module_id = it->second->module_id();
            record.domain_id = phase.domain_id;
            record.module_kind = to_string(it->second->module_kind());
            record.fidelity_level = to_string(it->second->fidelity_level());
            record.release_time_ps = request.release_time_ps;
            record.memory_latency_ps = request.memory_latency_ps;
            record.device_latency_ps = request.device_latency_ps;
            record.start_time_ps = result.start_time_ps;
            record.finish_time_ps = result.finish_time_ps;
            record.queue_delay_ps = result.queue_delay_ps;
            record.serialization_delay_ps = result.serialization_delay_ps;
            record.congestion_delay_ps = result.congestion_delay_ps;
            record.service_busy_time_ps = result.service_busy_time_ps;
            record.profile_queueing_delay_ps = result.profile_queueing_delay_ps;
            record.propagation_delay_ps = result.propagation_delay_ps;
            record.service_delay_ps = result.service_delay_ps;
            record.completion_delay_ps = result.completion_delay_ps;
            record.backpressure_delay_ps = result.backpressure_delay_ps;
            record.profile_id = result.profile_id;
            record.profile_selection = result.profile_selection;
            record.profile_asset_id = result.profile_asset_id;
            record.profile_asset_sha256 = result.profile_asset_sha256;
            record.profile_source_id = result.profile_source_id;
            record.profile_generation_path = result.profile_generation_path;
            record.profile_source_mode = result.profile_source_mode;
            record.profile_calibration_level = result.profile_calibration_level;
            record.profile_claim_scope = result.profile_claim_scope;
            record.elapsed_time_includes_queue_delay = result.elapsed_time_includes_queue_delay;
            record.has_service_busy_time = result.has_service_busy_time;
            record.resource_annotations = request.resource_annotations;
            for (const auto &[key, value] : result.backend_annotations)
                record.resource_annotations[key] = value;
            if (!result.profile_id.empty()) {
                record.resource_annotations["network_profile_id"] = result.profile_id;
                record.resource_annotations["network_profile_selection"] = result.profile_selection;
                record.resource_annotations["network_profile_asset_id"] = result.profile_asset_id;
                record.resource_annotations["network_profile_source_id"] = result.profile_source_id;
                record.resource_annotations["network_profile_generation_path"] = result.profile_generation_path;
                record.resource_annotations["network_profile_source_mode"] = result.profile_source_mode;
                record.resource_annotations["network_profile_calibration_level"] = result.profile_calibration_level;
                record.resource_annotations["network_profile_claim_scope"] = result.profile_claim_scope;
            }
            record.actual_path = result.actual_path;
            record.link_endpoints = result.link_endpoints;
            record.execution_events = result.execution_events;
            record.retransmission_count = result.retransmission_count;
            record.flow_control_stall_count = result.flow_control_stall_count;
            report.timeline.push_back(record);

            if (!result.fallback_reason.empty()) {
                report.fallback_reasons.push_back(phase.phase_id + ":" + result.fallback_reason);
            }

            phase_finish_times[phase.phase_id] = result.finish_time_ps;
            if (is_fatal_transfer_failure(result.fallback_reason)) {
                logical_time_ps = std::max(logical_time_ps, result.finish_time_ps);
                break;
            }

            HotspotTicket hotspot = fidelity_controller.escalate_module(phase, result);
            if (!hotspot.hotspot_type.empty()) {
                report.hotspots.push_back(hotspot);
            }

            logical_time_ps = std::max(logical_time_ps, result.finish_time_ps);
        }
    }

    for (const auto& [domain_id, module] : module_instances) {
        module->validate_execution_complete();
        report.module_stats[domain_id] = module->collect_stats();
    }

    report.end_to_end_latency_us = static_cast<double>(logical_time_ps) / 1e6;
    return report;
}

ScenarioSpec ScenarioLoader::load_from_file(const std::string& path) const {
    std::ifstream in(path);
    if (!in.is_open()) {
        throw std::runtime_error("failed to open scenario file: " + path);
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    return load_from_string(buffer.str());
}

ScenarioSpec ScenarioLoader::load_from_string(const std::string& content) const {
    JsonValue root = JsonParser(content).parse();
    if (!root.is_object()) {
        throw std::runtime_error("scenario root must be an object");
    }

    ScenarioSpec scenario;
    const JsonObject& root_obj = root.as_object();
    scenario.scenario_name = get_string(root_obj, "scenario_name", "tilesim_scenario");

    auto topology_it = root_obj.find("topology");
    if (topology_it != root_obj.end() && topology_it->second.is_object()) {
        const JsonObject& topology_obj = topology_it->second.as_object();
        scenario.topology.topology_name = get_string(topology_obj, "topology_name", "unnamed_topology");
        scenario.topology.topology_id = get_string(topology_obj, "topology_id");
        scenario.topology.routing_policies = get_string_map(topology_obj, "routing_policies");
        scenario.topology.transport_policies = get_string_map(topology_obj, "transport_policies");
        scenario.topology.calibration_profiles = get_string_map(topology_obj, "calibration_profiles");

        auto devices_it = topology_obj.find("devices");
        if (devices_it != topology_obj.end() && devices_it->second.is_array()) {
            for (const auto& device_value : devices_it->second.as_array()) {
                if (!device_value.is_object()) {
                    continue;
                }
                const JsonObject& device_obj = device_value.as_object();
                DeviceSpec device;
                device.device_id = get_string(device_obj, "device_id");
                device.device_type = get_string(device_obj, "device_type");
                device.group_id = get_string(device_obj, "group_id");
                device.gpu_model = get_string(device_obj, "gpu_model");
                scenario.topology.devices.push_back(device);
            }
        }

        auto links_it = topology_obj.find("links");
        if (links_it != topology_obj.end() && links_it->second.is_array()) {
            for (const auto& link_value : links_it->second.as_array()) {
                if (!link_value.is_object()) {
                    continue;
                }
                const JsonObject& link_obj = link_value.as_object();
                LinkSpec link;
                link.link_id = get_string(link_obj, "link_id");
                link.src_device = get_string(link_obj, "src_device");
                link.dst_device = get_string(link_obj, "dst_device");
                link.domain_id = get_string(link_obj, "domain_id");
                link.bandwidth_gbps = get_number(link_obj, "bandwidth_gbps", 0.0);
                link.latency_us = get_number(link_obj, "latency_us", 0.0);
                scenario.topology.links.push_back(link);
            }
        }

        auto bindings_it = topology_obj.find("module_bindings");
        if (bindings_it != topology_obj.end() && bindings_it->second.is_array()) {
            for (const auto& binding_value : bindings_it->second.as_array()) {
                if (!binding_value.is_object()) {
                    continue;
                }
                const JsonObject& binding_obj = binding_value.as_object();
                ModuleBindingSpec binding;
                binding.module_name = get_string(binding_obj, "module_name");
                binding.module_version = get_string(binding_obj, "module_version", "1");
                binding.module_kind = fabric_domain_kind_from_string(get_string(binding_obj, "module_kind", "scale_up"));
                binding.config_profile = get_string(binding_obj, "config_profile", "default");
                binding.override_params = get_string_map(binding_obj, "override_params");
                scenario.topology.module_bindings.push_back(binding);
            }
        }

        auto domains_it = topology_obj.find("domains");
        if (domains_it != topology_obj.end() && domains_it->second.is_array()) {
            for (const auto& domain_value : domains_it->second.as_array()) {
                if (!domain_value.is_object()) {
                    continue;
                }
                const JsonObject& domain_obj = domain_value.as_object();
                DomainSpec domain;
                domain.domain_id = get_string(domain_obj, "domain_id");
                domain.domain_type = fabric_domain_kind_from_string(get_string(domain_obj, "domain_type", "scale_up"));
                domain.member_devices = get_string_array(domain_obj, "member_devices");
                domain.module_binding = get_string(domain_obj, "module_binding");
                domain.network_type = get_string(domain_obj, "network_type");
                domain.default_fidelity = fidelity_level_from_string(get_string(domain_obj, "default_fidelity", "analytical"));
                domain.failure_policy = get_string(domain_obj, "failure_policy", "fallback");
                scenario.topology.domains.push_back(domain);
            }
        }
    }

    auto workload_it = root_obj.find("workload");
    if (workload_it != root_obj.end() && workload_it->second.is_object()) {
        const JsonObject& workload_obj = workload_it->second.as_object();
        auto requests_it = workload_obj.find("requests");
        if (requests_it != workload_obj.end() && requests_it->second.is_array()) {
            for (const auto& request_value : requests_it->second.as_array()) {
                if (!request_value.is_object()) {
                    continue;
                }
                const JsonObject& request_obj = request_value.as_object();
                RequestSpec request;
                request.request_id = get_string(request_obj, "request_id");
                request.batch_id = get_string(request_obj, "batch_id");
                request.phase = get_string(request_obj, "phase", "prefill");
                request.collective_type = get_string(request_obj, "collective_type", "AllReduce");
                request.message_size_bytes = static_cast<size_t>(
                    get_number(request_obj, "message_size_bytes",
                               get_number(request_obj, "message_size_mb", 1.0) * 1024.0 * 1024.0));
                request.tp_degree = static_cast<int>(get_number(request_obj, "tp_degree", 1.0));
                request.participants = get_string_array(request_obj, "participants");
                request.release_time_ps = static_cast<SimTime>(get_number(request_obj, "release_time_ps", 0.0));
                request.memory_latency_ps = static_cast<SimTime>(get_number(request_obj, "memory_latency_ps", 0.0));
                request.device_latency_ps = static_cast<SimTime>(get_number(request_obj, "device_latency_ps", 0.0));
                scenario.requests.push_back(request);
            }
        }
    }

    return scenario;
}

std::map<std::string, std::string> CalibrationLoader::load_profile_from_file(const std::string& path) const {
    std::ifstream in(path);
    if (!in.is_open()) {
        return {};
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    JsonValue root = JsonParser(buffer.str()).parse();
    if (!root.is_object()) {
        return {};
    }
    return get_string_map(root.as_object(), "profile");
}

void register_builtin_fabric_modules() {
    FabricRegistry& registry = FabricRegistry::instance();
#ifdef TILESIM_SUE_SYSTEMC_ADAPTER
    if (!registry.has_factory(systemc_name))
        registry.register_factory(systemc_name, make_systemc_module);
#endif
    if (!registry.has_factory("generic_scale_up_analytical")) {
        registry.register_factory("generic_scale_up_analytical", []() {
            return std::make_unique<GenericFabricModule>(
                "generic_scale_up_analytical",
                FabricDomainKind::ScaleUp,
                FidelityLevel::Analytical);
        });
    }
    if (!registry.has_factory("generic_scale_up_des")) {
        registry.register_factory("generic_scale_up_des", []() {
            return std::make_unique<GenericFabricModule>(
                "generic_scale_up_des",
                FabricDomainKind::ScaleUp,
                FidelityLevel::DES);
        });
    }
    if (!registry.has_factory("generic_scale_out_analytical")) {
        registry.register_factory("generic_scale_out_analytical", []() {
            return std::make_unique<GenericFabricModule>(
                "generic_scale_out_analytical",
                FabricDomainKind::ScaleOut,
                FidelityLevel::Analytical);
        });
    }
    if (!registry.has_factory("generic_scale_out_des")) {
        registry.register_factory("generic_scale_out_des", []() {
            return std::make_unique<GenericFabricModule>(
                "generic_scale_out_des",
                FabricDomainKind::ScaleOut,
                FidelityLevel::DES);
        });
    }
    if (!registry.has_factory("flow_scale_up_des")) {
        registry.register_factory("flow_scale_up_des", []() {
            return std::make_unique<FlowDesFabricModule>("flow_scale_up_des",
                                                         FabricDomainKind::ScaleUp);
        });
    }
    if (!registry.has_factory("flow_scale_out_des")) {
        registry.register_factory("flow_scale_out_des", []() {
            return std::make_unique<FlowDesFabricModule>("flow_scale_out_des",
                                                         FabricDomainKind::ScaleOut);
        });
    }
    if (!registry.has_factory("softue_scale_out_online_des")) {
        registry.register_factory("softue_scale_out_online_des", []() {
            return std::make_unique<NativeOnlineFabricModule>(NativeOnlineFabricModule::Backend::SoftUe);
        });
    }
    if (!registry.has_factory("ue_sim_scale_out_online_des")) {
        registry.register_factory("ue_sim_scale_out_online_des", []() {
            return std::make_unique<NativeOnlineFabricModule>(NativeOnlineFabricModule::Backend::UeSim);
        });
    }
    if (!registry.has_factory("sue_scale_up_des")) {
        registry.register_factory("sue_scale_up_des", []() { return std::make_unique<SueFabricModule>(); });
    }
#ifdef TILESIM_LEGACY_FABRIC
    if (!registry.has_factory("sue_adapter_stub")) {
        registry.register_factory("sue_adapter_stub", []() {
            return std::make_unique<GenericFabricModule>(
                "sue_adapter_stub",
                FabricDomainKind::ScaleUp,
                FidelityLevel::DES);
        });
    }
    if (!registry.has_factory("uec_adapter_stub")) {
        registry.register_factory("uec_adapter_stub", []() {
            return std::make_unique<GenericFabricModule>(
                "uec_adapter_stub",
                FabricDomainKind::ScaleOut,
                FidelityLevel::DES);
        });
    }
#endif
}

namespace {

JsonValue JsonParser::parse() {
    skip_ws();
    JsonValue root = parse_value();
    skip_ws();
    return root;
}

JsonValue JsonParser::parse_value() {
    skip_ws();
    if (pos_ >= text_.size()) {
        throw std::runtime_error("unexpected end of json");
    }
    const char ch = text_[pos_];
    if (ch == '{') {
        return JsonValue{parse_object()};
    }
    if (ch == '[') {
        return JsonValue{parse_array()};
    }
    if (ch == '"') {
        return JsonValue{parse_string()};
    }
    if (std::isdigit(static_cast<unsigned char>(ch)) || ch == '-') {
        return JsonValue{parse_number()};
    }
    if (match("true")) {
        return JsonValue{true};
    }
    if (match("false")) {
        return JsonValue{false};
    }
    if (match("null")) {
        return JsonValue{nullptr};
    }
    throw std::runtime_error("invalid json token");
}

JsonObject JsonParser::parse_object() {
    JsonObject obj;
    expect('{');
    skip_ws();
    if (peek('}')) {
        expect('}');
        return obj;
    }
    while (true) {
        skip_ws();
        std::string key = parse_string();
        skip_ws();
        expect(':');
        skip_ws();
        obj[key] = parse_value();
        skip_ws();
        if (peek('}')) {
            expect('}');
            break;
        }
        expect(',');
    }
    return obj;
}

JsonArray JsonParser::parse_array() {
    JsonArray arr;
    expect('[');
    skip_ws();
    if (peek(']')) {
        expect(']');
        return arr;
    }
    while (true) {
        arr.push_back(parse_value());
        skip_ws();
        if (peek(']')) {
            expect(']');
            break;
        }
        expect(',');
    }
    return arr;
}

std::string JsonParser::parse_string() {
    expect('"');
    std::ostringstream out;
    while (pos_ < text_.size()) {
        const char ch = text_[pos_++];
        if (ch == '"') {
            return out.str();
        }
        if (ch == '\\') {
            if (pos_ >= text_.size()) {
                throw std::runtime_error("unterminated escape");
            }
            const char escaped = text_[pos_++];
            switch (escaped) {
                case '"': out << '"'; break;
                case '\\': out << '\\'; break;
                case '/': out << '/'; break;
                case 'b': out << '\b'; break;
                case 'f': out << '\f'; break;
                case 'n': out << '\n'; break;
                case 'r': out << '\r'; break;
                case 't': out << '\t'; break;
                default: out << escaped; break;
            }
        } else {
            out << ch;
        }
    }
    throw std::runtime_error("unterminated string");
}

double JsonParser::parse_number() {
    const size_t start = pos_;
    if (text_[pos_] == '-') {
        ++pos_;
    }
    while (pos_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
        ++pos_;
    }
    if (pos_ < text_.size() && text_[pos_] == '.') {
        ++pos_;
        while (pos_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
            ++pos_;
        }
    }
    if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
        ++pos_;
        if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) {
            ++pos_;
        }
        while (pos_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
            ++pos_;
        }
    }
    return std::stod(text_.substr(start, pos_ - start));
}

void JsonParser::skip_ws() {
    while (pos_ < text_.size() && std::isspace(static_cast<unsigned char>(text_[pos_]))) {
        ++pos_;
    }
}

bool JsonParser::peek(char expected) const {
    return pos_ < text_.size() && text_[pos_] == expected;
}

void JsonParser::expect(char expected) {
    skip_ws();
    if (pos_ >= text_.size() || text_[pos_] != expected) {
        throw std::runtime_error(std::string("expected character: ") + expected);
    }
    ++pos_;
}

bool JsonParser::match(const char* token) {
    const size_t len = std::char_traits<char>::length(token);
    if (text_.compare(pos_, len, token) == 0) {
        pos_ += len;
        return true;
    }
    return false;
}

std::string get_string(const JsonObject& obj, const std::string& key, const std::string& default_value) {
    if (const auto* value = find_if_type<std::string>(obj, key)) {
        return *value;
    }
    return default_value;
}

double get_number(const JsonObject& obj, const std::string& key, double default_value) {
    if (const auto* value = find_if_type<double>(obj, key)) {
        return *value;
    }
    return default_value;
}

std::vector<std::string> get_string_array(const JsonObject& obj, const std::string& key) {
    std::vector<std::string> values;
    auto it = obj.find(key);
    if (it == obj.end() || !it->second.is_array()) {
        return values;
    }
    for (const auto& item : it->second.as_array()) {
        if (item.is_string()) {
            values.push_back(item.as_string());
        }
    }
    return values;
}

std::map<std::string, std::string> get_string_map(const JsonObject& obj, const std::string& key) {
    std::map<std::string, std::string> values;
    auto it = obj.find(key);
    if (it == obj.end() || !it->second.is_object()) {
        return values;
    }
    for (const auto& [map_key, map_value] : it->second.as_object()) {
        if (map_value.is_string()) {
            values[map_key] = map_value.as_string();
        } else if (map_value.is_number()) {
            std::ostringstream ss;
            ss << map_value.as_number();
            values[map_key] = ss.str();
        } else if (map_value.is_bool()) {
            values[map_key] = map_value.as_bool() ? "true" : "false";
        }
    }
    return values;
}

double lookup_param(const ModuleBindingSpec& binding, const std::string& key, double default_value) {
    auto it = binding.override_params.find(key);
    if (it == binding.override_params.end()) {
        return default_value;
    }
    try {
        return std::stod(it->second);
    } catch (...) {
        return default_value;
    }
}

bool parse_strict_double(const std::string &text, double &value) {
    if (text.empty())
        return false;
    size_t parsed = 0;
    try {
        value = std::stod(text, &parsed);
    } catch (...) {
        return false;
    }
    return parsed == text.size() && std::isfinite(value);
}

bool parse_strict_uint64(const std::string &text, uint64_t &value) {
    if (text.empty() ||
        !std::all_of(text.begin(), text.end(), [](const unsigned char ch) {
            return std::isdigit(ch) != 0;
        })) {
        return false;
    }
    size_t parsed = 0;
    try {
        value = std::stoull(text, &parsed);
    } catch (...) {
        return false;
    }
    return parsed == text.size();
}

bool known_profile_selection(const std::string &value) {
    return value == "exact" || value == "interpolated" || value == "portable_fallback";
}

bool known_profile_source_mode(const std::string &value) {
    return value == "real_trace" || value == "synthetic_trace" ||
           value == "compatibility_harness_trace";
}

bool known_profile_calibration_level(const std::string &value) {
    return value == "uncalibrated" || value == "partially_calibrated" ||
           value == "calibrated" || value == "held_out_validated";
}

bool known_profile_claim_scope(const std::string &value) {
    return value == "exploratory" || value == "comparative" ||
           value == "calibrated_prediction" || value == "held_out_validation" ||
           value == "awaiting_calibration";
}

std::string lookup_string(const ModuleBindingSpec &binding, const std::string &key,
                          const std::string &default_value) {
    const auto it = binding.override_params.find(key);
    return it == binding.override_params.end() ? default_value : it->second;
}

const DomainSpec* find_domain(const TopologySpec& topology, FabricDomainKind kind) {
    for (const auto& domain : topology.domains) {
        if (domain.domain_type == kind) {
            return &domain;
        }
    }
    return nullptr;
}

const DomainSpec *find_owning_domain(const TopologySpec &topology, const FabricDomainKind kind,
                                     const std::vector<std::string> &participants) {
    if (participants.empty()) {
        return nullptr;
    }
    for (const auto &domain : topology.domains) {
        if (domain.domain_type != kind) {
            continue;
        }
        const bool owns_all = std::all_of(
            participants.begin(), participants.end(), [&](const std::string &participant) {
                return std::find(domain.member_devices.begin(), domain.member_devices.end(),
                                 participant) != domain.member_devices.end();
            });
        if (owns_all) {
            return &domain;
        }
    }
    return nullptr;
}

const ModuleBindingSpec* find_binding(const TopologySpec& topology, const std::string& binding_name) {
    for (const auto& binding : topology.module_bindings) {
        if (binding.module_name == binding_name) {
            return &binding;
        }
    }
    return nullptr;
}

std::vector<std::string> default_participants(const TopologySpec& topology, int tp_degree) {
    std::vector<std::string> ids;
    for (const auto& device : topology.devices) {
        if (device.device_type == "GPU") {
            ids.push_back(device.device_id);
        }
    }
    if (tp_degree > 0 && static_cast<size_t>(tp_degree) < ids.size()) {
        ids.resize(static_cast<size_t>(tp_degree));
    }
    return ids;
}

std::map<std::string, std::string>
participant_groups_for(const TopologySpec &topology, const std::vector<std::string> &participants) {
    std::map<std::string, std::string> groups;
    for (const auto &participant : participants) {
        const auto device = std::find_if(
            topology.devices.begin(), topology.devices.end(),
            [&](const DeviceSpec &candidate) { return candidate.device_id == participant; });
        if (device != topology.devices.end() && !device->group_id.empty()) {
            groups[participant] = device->group_id;
        }
    }
    return groups;
}

std::vector<std::vector<std::string>>
participant_partitions_for(const TopologySpec &topology,
                           const std::vector<std::string> &participants) {
    const auto participant_groups = participant_groups_for(topology, participants);
    std::map<std::string, std::vector<std::string>> partitions;
    for (const auto &participant : participants) {
        const auto group = participant_groups.find(participant);
        partitions[group == participant_groups.end() ? "default" : group->second].push_back(
            participant);
    }
    std::vector<std::vector<std::string>> result;
    result.reserve(partitions.size());
    for (auto &[group, members] : partitions) {
        (void)group;
        if (!members.empty()) {
            result.push_back(std::move(members));
        }
    }
    return result;
}

std::string lower_copy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

std::string resolve_collective_algorithm(const RequestSpec& request,
                                         const TopologySpec& topology,
                                         FabricDomainKind kind) {
    const std::string collective = lower_copy(request.collective_type.empty()
        ? std::string("collective")
        : request.collective_type);
    const std::string domain = to_string(kind);
    const std::vector<std::string> keys = {
        collective + "." + domain + ".algorithm",
        collective + ".algorithm",
        domain + ".algorithm",
        "collective_algorithm"
    };
    for (const auto& key : keys) {
        const auto it = topology.transport_policies.find(key);
        if (it != topology.transport_policies.end() && !it->second.empty()) {
            return lower_copy(it->second);
        }
    }
    if (kind == FabricDomainKind::ScaleOut) {
        return "tree";
    }
    if (collective == "allreduce" || collective == "allgather") {
        return "ring";
    }
    if (collective == "broadcast" || collective == "reduce") {
        return "tree";
    }
    return "direct";
}

std::string compatible_collective_algorithm(const std::string &collective_type,
                                            const std::string &algorithm) {
    const std::string collective = lower_copy(collective_type);
    std::string requested = lower_copy(algorithm);
    if (collective == "reduce" || collective == "broadcast") {
        return "tree";
    }
    if (collective == "allreduce" || collective == "allgather") {
        if (requested == "ring" || requested == "tree" || requested == "hierarchical") {
            return requested;
        }
        return "ring";
    }
    if (collective == "alltoall") {
        return requested == "hierarchical" ? requested : "ring";
    }
    if (collective == "reducescatter" || collective == "sendrecv") {
        return "ring";
    }
    return requested;
}

size_t collective_round_count(const std::string &algorithm, const std::string &collective_type,
                              const std::vector<std::string> &participant_ids,
                              const size_t message_bytes, const TopologySpec &topology) {
    const size_t participants = std::max<size_t>(1, participant_ids.size());
    const std::string collective = lower_copy(collective_type);
    if (algorithm == "hierarchical" && message_bytes > 0 && !participant_ids.empty()) {
        Collective::CollectiveOperation operation;
        operation.collective_id = "round_count";
        operation.request_id = "round_count";
        operation.fragment_id = "round_count";
        operation.model_execution_call_id = "round_count";
        operation.collective_type = collective;
        operation.algorithm = Collective::CollectiveAlgorithm::Hierarchical;
        operation.participants = participant_ids;
        operation.participant_groups = participant_groups_for(topology, participant_ids);
        operation.message_bytes = message_bytes;
        operation.chunk_bytes = message_bytes;
        Collective::CollectiveStateMachine semantics;
        const auto submitted = semantics.submit(operation);
        const auto plan = semantics.plans().find(operation.collective_id);
        if (submitted.succeeded() && plan != semantics.plans().end() && !plan->second.empty()) {
            const auto last_round = std::max_element(
                plan->second.begin(), plan->second.end(),
                [](const auto &lhs, const auto &rhs) { return lhs.round < rhs.round; });
            return static_cast<size_t>(last_round->round + 1);
        }
    }
    if (algorithm == "ring") {
        const size_t ring_rounds = std::max<size_t>(1, participants - 1);
        if (collective == "sendrecv") {
            return 1;
        }
        return collective == "allreduce" ? 2 * ring_rounds : ring_rounds;
    }
    if (algorithm == "tree") {
        size_t levels = 0;
        size_t covered = 1;
        while (covered < participants) {
            covered *= 2;
            ++levels;
        }
        const size_t tree_levels = std::max<size_t>(1, levels);
        return collective == "allreduce" || collective == "allgather" ? 2 * tree_levels
                                                                      : tree_levels;
    }
    return 1;
}

} // namespace

} // namespace Fabric
} // namespace TileSim
